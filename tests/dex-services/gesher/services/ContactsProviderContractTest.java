/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package gesher.services;

import android.Manifest;
import android.app.ContentProviderHolder;
import android.app.GesherSettingsContext;
import android.app.IActivityManager;
import android.app.IApplicationThread;
import android.content.AttributionSource;
import android.content.ComponentName;
import android.content.ContentProvider;
import android.content.ContentProviderOperation;
import android.content.ContentProviderResult;
import android.content.ContentResolver;
import android.content.ContentUris;
import android.content.ContentValues;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.IContentProvider;
import android.content.IContentService;
import android.content.Intent;
import android.content.OperationApplicationException;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.PackageParser;
import android.content.pm.ProviderInfo;
import android.content.pm.Signature;
import android.content.pm.SystemFeaturesCache;
import android.content.res.AssetFileDescriptor;
import android.content.res.AssetManager;
import android.database.ContentObserver;
import android.database.Cursor;
import android.database.IContentObserver;
import android.database.sqlite.SQLiteDatabase;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.hardware.display.IDisplayManager;
import android.net.Uri;
import android.os.Binder;
import android.os.IBinder;
import android.os.IServiceManager;
import android.os.Looper;
import android.os.LocaleList;
import android.os.Process;
import android.os.ServiceManager;
import android.permission.IPermissionChecker;
import android.permission.IPermissionManager;
import android.provider.ContactsContract;
import android.provider.OpenableColumns;
import android.system.Os;
import com.android.internal.app.IAppOpsService;
import com.android.internal.pm.parsing.pkg.PackageImpl;
import com.android.internal.pm.pkg.component.ParsedProviderImpl;
import com.android.internal.pm.pkg.component.ParsedUsesPermissionImpl;
import com.gesher.server.ActivityManagerService;
import com.gesher.server.ActivityTaskManagerService;
import com.gesher.server.ApkPackage;
import com.gesher.server.PackageManagerService;
import com.gesher.server.Services;
import com.gesher.server.SharedLibraryGraph;
import com.gesher.server.StandIn;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.stream.Stream;
import sun.misc.Unsafe;

/**
 * Contract tests for the built-in SQLite-backed {@code content://com.android.contacts}
 * provider, covering {@link ContactsContract} schema and persistence, strict
 * {@code SQLiteQueryBuilder}, loose {@code phone_lookup} matching and
 * auto-{@code data4}, transactional {@link ContentProvider#applyBatch}, sync-adapter
 * soft/hard deletes, display-name fallback chain, AppOps/URI-grant enforcement, and
 * removal of the legacy {@code content://contacts} authority.
 */
public final class ContactsProviderContractTest {
    private static final String BUILT_IN_PKG = "android";
    private static final String PKG_NONE = "fixture.contacts.none";
    private static final String PKG_READ = "fixture.contacts.read";
    private static final String PKG_WRITE = "fixture.contacts.write";
    private static final String PKG_LEGACY = "fixture.contacts.legacy";
    private static final int READ_FLAG = Intent.FLAG_GRANT_READ_URI_PERMISSION;

    private static int sChecks;

    private interface Operation {
        void run() throws Exception;
    }

    private static synchronized void check(boolean ok, String reason) {
        if (!ok) throw new AssertionError(reason);
        sChecks++;
    }

    private static void rejects(Class<? extends Throwable> expected, Operation op) throws Exception {
        try {
            op.run();
        } catch (InvocationTargetException wrapped) {
            Throwable cause = wrapped.getCause();
            check(expected.isInstance(cause), "Wrong failure cause: " + cause);
            return;
        } catch (Throwable failure) {
            check(expected.isInstance(failure), "Wrong failure: " + failure);
            return;
        }
        throw new AssertionError("Expected " + expected.getSimpleName());
    }

    private static Field field(Class<?> type, String name) throws Exception {
        Field f = type.getDeclaredField(name);
        f.setAccessible(true);
        return f;
    }

    private static Method method(Class<?> type, String name, Class<?>... params) throws Exception {
        Method m = type.getDeclaredMethod(name, params);
        m.setAccessible(true);
        return m;
    }

    private static Object construct(Class<?> type, Class<?>[] params, Object... args) throws Exception {
        Constructor<?> c = type.getDeclaredConstructor(params);
        c.setAccessible(true);
        try {
            return c.newInstance(args);
        } catch (InvocationTargetException wrapped) {
            Throwable cause = wrapped.getCause();
            if (cause instanceof Exception) throw (Exception) cause;
            if (cause instanceof Error) throw (Error) cause;
            throw wrapped;
        }
    }

    private static Context observerRecordingContext(ContentProvider provider, List<Uri> notifications) {
        return observerRecordingContext(provider, notifications, null);
    }

    private static Context observerRecordingContext(ContentProvider provider, List<Uri> notifications,
            List<Boolean> syncRequests) {
        return observerRecordingContext(provider, notifications, syncRequests, null);
    }

    private static Context observerRecordingContext(ContentProvider provider, List<Uri> notifications,
            List<Boolean> syncRequests, List<Intent> broadcasts) {
        class TestContext extends ContextWrapper {
            ContentResolver resolver;
            TestContext() { super(GesherSettingsContext.get()); }
            @Override public String getPackageName() { return BUILT_IN_PKG; }
            @Override public String getOpPackageName() { return BUILT_IN_PKG; }
            @Override public int getUserId() { return 0; }
            @Override public ApplicationInfo getApplicationInfo() { return new ApplicationInfo(); }
            @Override public Object getSystemService(String name) { return null; }
            @Override public ContentResolver getContentResolver() { return resolver; }
            @Override public void sendBroadcast(Intent intent, String receiverPermission) {
                if (broadcasts == null) return;
                check(Manifest.permission.READ_CONTACTS.equals(receiverPermission),
                        "Profile broadcast requires contact access");
                check(Binder.getCallingUid() == Process.myUid(), "Profile broadcast uses server identity");
                broadcasts.add(intent);
            }
        }
        TestContext ctx = new TestContext();
        ctx.resolver = new ContentResolver(ctx) {
            @Override protected IContentProvider acquireProvider(Context c, String name) { throw new AssertionError(); }
            @Override protected IContentProvider acquireUnstableProvider(Context c, String name) { throw new AssertionError(); }
            @Override public boolean releaseProvider(IContentProvider p) { return true; }
            @Override public boolean releaseUnstableProvider(IContentProvider p) { return true; }
            @Override public void unstableProviderDied(IContentProvider p) { }
            @Override public void notifyChange(Uri uri, ContentObserver observer, boolean syncToNetwork) {
                check(!Thread.holdsLock(provider), "Observer notified under provider lock");
                check(Binder.getCallingUid() == Process.myUid(), "Observer notification leaked caller UID");
                notifications.add(uri);
                if (syncRequests != null) syncRequests.add(syncToNetwork);
            }
        };
        return ctx;
    }

    private static ContentProvider newContactsProvider(PackageManagerService pm,
            ActivityTaskManagerService atm, File dbFile) throws Exception {
        Class<?> type = Class.forName("com.gesher.server.ContactsProvider");
        return (ContentProvider) construct(type,
                new Class<?>[] { PackageManagerService.class, ActivityTaskManagerService.class, File.class },
                pm, atm, dbFile);
    }

    private static void testContactsSchemaViewsStrictAndFallback(File dbDir) throws Exception {
        File dbFile = new File(dbDir, "contacts-schema.db");
        List<Uri> notifications = new ArrayList<>();
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo attachedInfo = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);

        ContentProvider provider = newContactsProvider(null, null, dbFile);
        provider.attachInfo(observerRecordingContext(provider, notifications), attachedInfo);
        try {
            // Default local directory seeded on clean database
            try (Cursor dir = provider.query(ContactsContract.Directory.CONTENT_URI,
                    new String[] { ContactsContract.Directory._ID, ContactsContract.Directory.PACKAGE_NAME },
                    null, null, null)) {
                check(dir != null && dir.getCount() == 1 && dir.moveToFirst()
                        && dir.getLong(0) == 0L && BUILT_IN_PKG.equals(dir.getString(1)),
                        "Default local Contacts directory seeded");
            }

            // Legacy content://contacts authority is removed / unsupported
            rejects(IllegalArgumentException.class,
                    () -> provider.getType(Uri.parse("content://contacts/people")));
            rejects(IllegalArgumentException.class,
                    () -> provider.query(Uri.parse("content://contacts/people"), null, null, null, null));
            rejects(IllegalArgumentException.class,
                    () -> provider.query(Uri.parse("content://contacts/phones"), null, null, null, null));

            // Strict SQLiteQueryBuilder rejects unknown columns in projection or selection
            rejects(IllegalArgumentException.class,
                    () -> provider.query(ContactsContract.Contacts.CONTENT_URI,
                            new String[] { "no_such_col" }, null, null, null));
            rejects(IllegalArgumentException.class,
                    () -> provider.query(ContactsContract.Contacts.CONTENT_URI,
                            new String[] { ContactsContract.Contacts._ID }, "no_such_col = 1", null, null));
            rejects(IllegalArgumentException.class,
                    () -> provider.query(ContactsContract.Data.CONTENT_URI,
                            new String[] { "bogus_col" }, null, null, null));

            // Insert two contacts for sort_key ordering and the public projections.
            ContentValues rc1 = new ContentValues();
            rc1.put(ContactsContract.RawContacts.ACCOUNT_TYPE, "local");
            rc1.put(ContactsContract.RawContacts.ACCOUNT_NAME, "device");
            Uri raw1Uri = provider.insert(ContactsContract.RawContacts.CONTENT_URI, rc1);
            long raw1 = ContentUris.parseId(raw1Uri);
            Uri rawEntity = Uri.withAppendedPath(raw1Uri, "entity");
            try (Cursor c = provider.query(rawEntity,
                    new String[] {"_id", "data_id"}, null, null, null)) {
                check(c != null && c.getCount() == 1 && c.moveToFirst()
                        && c.getLong(0) == raw1 && c.isNull(1),
                        "Raw entity retains a raw contact with no data rows");
            }
            Uri unknownDirectory = ContactsContract.Contacts.CONTENT_URI.buildUpon()
                    .appendQueryParameter(ContactsContract.DIRECTORY_PARAM_KEY, "424242").build();
            check(provider.query(unknownDirectory, null, null, null, null) == null,
                    "An absent directory does not return local contacts");

            // Display-name fallback chain exercise on raw1:
            // Email -> Phone -> Organization -> Nickname -> Composed StructuredName -> DisplayName
            ContentValues phoneCv = new ContentValues();
            phoneCv.put(ContactsContract.Data.RAW_CONTACT_ID, raw1);
            phoneCv.put(ContactsContract.Data.MIMETYPE, ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE);
            phoneCv.put(ContactsContract.CommonDataKinds.Phone.NUMBER, "+972 50-234-5678");
            phoneCv.put(ContactsContract.CommonDataKinds.Phone.TYPE, ContactsContract.CommonDataKinds.Phone.TYPE_MOBILE);
            Uri phoneUri = provider.insert(ContactsContract.Data.CONTENT_URI, phoneCv);
            try (Cursor c = provider.query(ContactsContract.Contacts.CONTENT_URI,
                    new String[] { ContactsContract.Contacts.DISPLAY_NAME, ContactsContract.Contacts.DISPLAY_NAME_SOURCE,
                            ContactsContract.Contacts.HAS_PHONE_NUMBER, "sort_key", "phonebook_label" },
                    null, null, null)) {
                check(c != null && c.moveToFirst() && "+972 50-234-5678".equals(c.getString(0))
                        && c.getInt(1) == ContactsContract.DisplayNameSources.PHONE
                        && c.getInt(2) == 1 && "+972 50-234-5678".equals(c.getString(3))
                            && "#".equals(c.getString(4)),
                        "Display name falls back to Phone when higher sources absent");
            }
            // Verify auto-populated data4 normalized phone number
            try (Cursor c = provider.query(phoneUri,
                    new String[] { ContactsContract.CommonDataKinds.Phone.NORMALIZED_NUMBER }, null, null, null)) {
                check(c != null && c.moveToFirst() && "+972502345678".equals(c.getString(0)),
                        "Auto-computes data4 normalized_number on Phone insert");
            }
            try (Cursor c = provider.query(ContactsContract.RawContactsEntity.CONTENT_URI,
                    new String[] {"_id", "data_id"}, "_id = ?",
                    new String[] {Long.toString(raw1)}, null)) {
                check(c != null && c.getCount() == 1 && c.moveToFirst()
                        && c.getLong(0) == raw1 && c.getLong(1) == ContentUris.parseId(phoneUri),
                        "Raw contact entities expose distinct raw-contact and data IDs");
            }
            ContentValues group = new ContentValues();
            group.put(ContactsContract.Groups.TITLE, "Test group");
            long groupId = ContentUris.parseId(provider.insert(ContactsContract.Groups.CONTENT_URI, group));
            ContentValues member = new ContentValues();
            member.put(ContactsContract.Data.RAW_CONTACT_ID, raw1);
            member.put(ContactsContract.Data.MIMETYPE,
                    ContactsContract.CommonDataKinds.GroupMembership.CONTENT_ITEM_TYPE);
            member.put(ContactsContract.CommonDataKinds.GroupMembership.GROUP_ROW_ID, groupId);
            Uri membership = provider.insert(ContactsContract.Data.CONTENT_URI, member);
            try (Cursor c = provider.query(ContactsContract.Groups.CONTENT_SUMMARY_URI,
                    new String[] {ContactsContract.Groups.SUMMARY_COUNT,
                            ContactsContract.Groups.SUMMARY_WITH_PHONES},
                    "_id = ?", new String[] {Long.toString(groupId)}, null)) {
                check(c != null && c.moveToFirst() && c.getInt(0) == 1 && c.getInt(1) == 1,
                        "Group summary counts real contact and phone memberships");
            }
            check(provider.delete(ContentUris.withAppendedId(ContactsContract.Groups.CONTENT_URI,
                    groupId), null, null) == 1, "Group delete removes the group");
            try (Cursor c = provider.query(membership, new String[] {"_id"}, null, null, null)) {
                check(c.getCount() == 0, "Group delete clears its membership rows");
            }

            ContentValues emailCv = new ContentValues();
            emailCv.put(ContactsContract.Data.RAW_CONTACT_ID, raw1);
            emailCv.put(ContactsContract.Data.MIMETYPE, ContactsContract.CommonDataKinds.Email.CONTENT_ITEM_TYPE);
            emailCv.put(ContactsContract.CommonDataKinds.Email.ADDRESS, "ada@example.org");
            Uri emailUri = provider.insert(ContactsContract.Data.CONTENT_URI, emailCv);
            try (Cursor c = provider.query(ContactsContract.Contacts.CONTENT_URI,
                    new String[] { ContactsContract.Contacts.DISPLAY_NAME, ContactsContract.Contacts.DISPLAY_NAME_SOURCE },
                    null, null, null)) {
                check(c != null && c.moveToFirst() && "+972 50-234-5678".equals(c.getString(0))
                        && c.getInt(1) == ContactsContract.DisplayNameSources.PHONE,
                        "Phone takes precedence over Email for display_name");
            }

            ContentValues orgCv = new ContentValues();
            orgCv.put(ContactsContract.Data.RAW_CONTACT_ID, raw1);
            orgCv.put(ContactsContract.Data.MIMETYPE, ContactsContract.CommonDataKinds.Organization.CONTENT_ITEM_TYPE);
            orgCv.put(ContactsContract.CommonDataKinds.Organization.COMPANY, "Analytical Engines");
            Uri orgUri = provider.insert(ContactsContract.Data.CONTENT_URI, orgCv);
            try (Cursor c = provider.query(ContactsContract.Contacts.CONTENT_URI,
                    new String[] { ContactsContract.Contacts.DISPLAY_NAME, ContactsContract.Contacts.DISPLAY_NAME_SOURCE },
                    null, null, null)) {
                check(c != null && c.moveToFirst() && "Analytical Engines".equals(c.getString(0))
                        && c.getInt(1) == ContactsContract.DisplayNameSources.ORGANIZATION,
                        "Organization takes precedence over Phone for display_name");
            }

            ContentValues nickCv = new ContentValues();
            nickCv.put(ContactsContract.Data.RAW_CONTACT_ID, raw1);
            nickCv.put(ContactsContract.Data.MIMETYPE, ContactsContract.CommonDataKinds.Nickname.CONTENT_ITEM_TYPE);
            nickCv.put(ContactsContract.CommonDataKinds.Nickname.NAME, "Byronic");
            Uri nickUri = provider.insert(ContactsContract.Data.CONTENT_URI, nickCv);
            try (Cursor c = provider.query(ContactsContract.Contacts.CONTENT_URI,
                    new String[] { ContactsContract.Contacts.DISPLAY_NAME, ContactsContract.Contacts.DISPLAY_NAME_SOURCE },
                    null, null, null)) {
                check(c != null && c.moveToFirst() && "Byronic".equals(c.getString(0))
                        && c.getInt(1) == ContactsContract.DisplayNameSources.NICKNAME,
                        "Nickname takes precedence over Organization");
            }

            // StructuredName composed from GIVEN_NAME + FAMILY_NAME when DISPLAY_NAME is omitted
            ContentValues structComposed = new ContentValues();
            structComposed.put(ContactsContract.Data.RAW_CONTACT_ID, raw1);
            structComposed.put(ContactsContract.Data.MIMETYPE,
                    ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE);
            structComposed.put(ContactsContract.CommonDataKinds.StructuredName.GIVEN_NAME, "Ada");
            structComposed.put(ContactsContract.CommonDataKinds.StructuredName.FAMILY_NAME, "Lovelace");
            Uri nameUri = provider.insert(ContactsContract.Data.CONTENT_URI, structComposed);
            try (Cursor c = provider.query(ContactsContract.Contacts.CONTENT_URI,
                    new String[] { ContactsContract.Contacts.DISPLAY_NAME,
                            ContactsContract.Contacts.DISPLAY_NAME_ALTERNATIVE,
                            ContactsContract.Contacts.DISPLAY_NAME_SOURCE,
                            "sort_key", "phonebook_label", "phonebook_bucket" },
                    null, null, null)) {
                check(c != null && c.moveToFirst()
                        && "Ada Lovelace".equals(c.getString(0))
                        && "Lovelace, Ada".equals(c.getString(1))
                        && c.getInt(2) == ContactsContract.DisplayNameSources.STRUCTURED_NAME
                        && "Ada Lovelace".equals(c.getString(3))
                        && "A".equals(c.getString(4))
                        && c.getInt(5) > 0,
                        "Composed StructuredName populates display_name, alt, sort_key, phonebook_label");
            }

            // Explicit StructuredName.DISPLAY_NAME overrides composed parts, and deleting reverses fallback
            ContentValues rename = new ContentValues();
            rename.put(ContactsContract.CommonDataKinds.StructuredName.DISPLAY_NAME, "Augusta Ada");
            check(provider.update(nameUri, rename, null, null) == 1, "Update StructuredName DISPLAY_NAME");
            check(provider.delete(nameUri, null, null) == 1, "Delete StructuredName reverses fallback");
            try (Cursor c = provider.query(ContactsContract.Contacts.CONTENT_URI,
                    new String[] { ContactsContract.Contacts.DISPLAY_NAME }, null, null, null)) {
                check(c != null && c.moveToFirst() && "Byronic".equals(c.getString(0)),
                        "Deleting StructuredName falls back to Nickname");
            }
            check(provider.delete(nickUri, null, null) == 1, "Delete Nickname");
            check(provider.delete(orgUri, null, null) == 1, "Delete Organization");
            check(provider.delete(emailUri, null, null) == 1, "Delete Email");
            try (Cursor c = provider.query(ContactsContract.Contacts.CONTENT_URI,
                    new String[] { ContactsContract.Contacts.DISPLAY_NAME }, null, null, null)) {
                check(c != null && c.moveToFirst() && "+972 50-234-5678".equals(c.getString(0)),
                        "Deleting higher sources falls back down to Phone");
            }

            // Insert second contact with "Zed Smith" and test ORDER BY sort_key + PhoneLookup loose match
            ContentValues rc2 = new ContentValues();
            Uri raw2Uri = provider.insert(ContactsContract.RawContacts.CONTENT_URI, rc2);
            long raw2 = ContentUris.parseId(raw2Uri);
            ContentValues rc2Name = new ContentValues();
            rc2Name.put(ContactsContract.Data.RAW_CONTACT_ID, raw2);
            rc2Name.put(ContactsContract.Data.MIMETYPE, ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE);
            rc2Name.put(ContactsContract.CommonDataKinds.StructuredName.DISPLAY_NAME, "Zed Smith");
            provider.insert(ContactsContract.Data.CONTENT_URI, rc2Name);
            ContentValues rc2Phone = new ContentValues();
            rc2Phone.put(ContactsContract.Data.RAW_CONTACT_ID, raw2);
            rc2Phone.put(ContactsContract.Data.MIMETYPE, ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE);
            rc2Phone.put(ContactsContract.CommonDataKinds.Phone.NUMBER, "050-2345671");
            provider.insert(ContactsContract.Data.CONTENT_URI, rc2Phone);

            // Locale-aware sort and public columns on Contacts and Data.
            try (Cursor c = provider.query(ContactsContract.Contacts.CONTENT_URI,
                    new String[] { ContactsContract.Contacts.DISPLAY_NAME, "sort_key", "photo_file_id",
                            "times_used", "last_time_used", "contact_presence", "contact_status" },
                    null, null, "sort_key ASC")) {
                check(c != null && c.getCount() == 2 && c.moveToFirst()
                        && "+972 50-234-5678".equals(c.getString(0))
                        && c.moveToNext() && "Zed Smith".equals(c.getString(0)),
                        "ORDER BY sort_key works across the Contacts schema");
            }

            // phone_lookup loose matching: 0502345678 matches +972 50-234-5678; short "1" does NOT match 050-2345671
            try (Cursor c = provider.query(
                    Uri.withAppendedPath(ContactsContract.PhoneLookup.CONTENT_FILTER_URI, Uri.encode("0502345678")),
                    new String[] { ContactsContract.PhoneLookup.DISPLAY_NAME,
                            ContactsContract.PhoneLookup.NORMALIZED_NUMBER },
                    null, null, null)) {
                check(c != null && c.getCount() == 1 && c.moveToFirst()
                        && "+972502345678".equals(c.getString(1)),
                        "phone_lookup/0502345678 loosely matches +972 50-234-5678");
            }
            try (Cursor c = provider.query(
                    Uri.withAppendedPath(ContactsContract.PhoneLookup.CONTENT_FILTER_URI, Uri.encode("1")),
                    new String[] { ContactsContract.PhoneLookup._ID }, null, null, null)) {
                check(c != null && c.getCount() == 0,
                        "phone_lookup/1 must not false-match 050-2345671");
            }
        } finally {
            provider.shutdown();
        }
    }

    private static void testOrdinaryDiscoveryRoutes(File dbDir) throws Exception {
        List<Boolean> sync = new ArrayList<>();
        ContentProvider provider = newContactsProvider(null, null, new File(dbDir, "contacts-discovery.db"));
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo info = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);
        provider.attachInfo(observerRecordingContext(provider, new ArrayList<>(), sync), info);
        try {
            Uri status = ContactsContract.ProviderStatus.CONTENT_URI;
            long creationTime;
            try (Cursor c = provider.query(status, null, null, null, null)) {
                check(c.moveToFirst() && c.getInt(0) == ContactsContract.ProviderStatus.STATUS_EMPTY,
                        "fresh database reports empty status");
                creationTime = c.getLong(1);
                check(creationTime > 0, "provider reports its creation timestamp");
            }
            Uri raw = provider.insert(ContactsContract.RawContacts.CONTENT_URI, new ContentValues());
            long rawId = ContentUris.parseId(raw);
            long contactId;
            try (Cursor c = provider.query(raw, new String[] {"contact_id"}, null, null, null)) {
                check(c.moveToFirst(), "ordinary raw contact resolves its aggregate");
                contactId = c.getLong(0);
            }
            try (Cursor c = provider.query(status, null, null, null, null)) {
                check(c.moveToFirst() && c.getInt(0) == ContactsContract.ProviderStatus.STATUS_NORMAL
                        && c.getLong(1) == creationTime, "provider status follows ordinary contact data");
            }
            ContentValues data = new ContentValues();
            data.put("raw_contact_id", rawId);
            data.put("mimetype", ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE);
            data.put("data1", "+16505550100");
            Uri phone = provider.insert(ContactsContract.Data.CONTENT_URI, data);
            Uri enterprise = Uri.withAppendedPath(ContactsContract.PhoneLookup.ENTERPRISE_CONTENT_FILTER_URI,
                    "+16505550100");
            try (Cursor c = provider.query(enterprise, new String[] {"_id"}, null, null, null)) {
                check(c.moveToFirst() && c.getLong(0) == contactId && c.getCount() == 1,
                        "enterprise phone lookup returns its genuine primary-user contact");
            }
            data.put("mimetype", ContactsContract.CommonDataKinds.SipAddress.CONTENT_ITEM_TYPE);
            data.put("data1", "fixture@example.invalid");
            Uri sip = provider.insert(ContactsContract.Data.CONTENT_URI, data);
            data.put("mimetype", ContactsContract.CommonDataKinds.Email.CONTENT_ITEM_TYPE);
            Uri email = provider.insert(ContactsContract.Data.CONTENT_URI, data);
            Uri callables = Uri.withAppendedPath(ContactsContract.Data.CONTENT_URI, "callables");
            check(count(provider, callables) == 2
                            && count(provider, ContentUris.withAppendedId(callables, ContentUris.parseId(sip))) == 1,
                    "callables contain phone and SIP rows without email rows");
            Uri callableFilter = Uri.withAppendedPath(Uri.withAppendedPath(callables, "filter"), "fixture@");
            check(count(provider, callableFilter) == 1, "callable filter matches the SIP address prefix");
            check(count(provider, callableFilter.buildUpon().appendQueryParameter("search_phone_number", "false")
                    .appendQueryParameter("search_display_name", "false").build()) == 0,
                    "callable filter honors disabling both address and display-name search");
            Uri numberFilter = Uri.withAppendedPath(Uri.withAppendedPath(callables, "filter"), "+1 (650)");
            check(count(provider, numberFilter) == 1, "callable filter normalizes a dialed prefix");
            Uri allFiltered = Uri.withAppendedPath(callables, "filter");
            data.put("mimetype", ContactsContract.CommonDataKinds.SipAddress.CONTENT_ITEM_TYPE);
            Uri duplicate = provider.insert(ContactsContract.Data.CONTENT_URI, data);
            check(count(provider, allFiltered) == 2 && count(provider, callables) == 3
                    && count(provider, callables.buildUpon()
                            .appendQueryParameter(ContactsContract.REMOVE_DUPLICATE_ENTRIES, "true").build()) == 2,
                    "callable filter and opt-in deduplication collapse addresses within a contact");
            Uri duplicateItem = ContentUris.withAppendedId(callables, ContentUris.parseId(duplicate));
            ContentValues changedSip = new ContentValues();
            changedSip.put("data1", "updated@example.invalid");
            check(provider.update(duplicateItem, changedSip, null, null) == 1
                    && count(provider, allFiltered) == 3 && provider.delete(duplicateItem, null, null) == 1,
                    "callable item supports update then delete of the selected SIP row");
            Uri emailAlias = ContentUris.withAppendedId(callables, ContentUris.parseId(email));
            check(provider.delete(emailAlias, null, null) == 0 && count(provider, email) == 1,
                    "callable item mutation excludes non-callable data");
            data.put("mimetype", ContactsContract.CommonDataKinds.Organization.CONTENT_ITEM_TYPE);
            data.put("data1", "Acme Foundation");
            provider.insert(ContactsContract.Data.CONTENT_URI, data);
            data.put("mimetype", ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE);
            data.put("data1", "Bee Contact");
            provider.insert(ContactsContract.Data.CONTENT_URI, data);
            Uri organization = Uri.withAppendedPath(allFiltered, "Acme");
            check(count(provider, organization.buildUpon().appendQueryParameter("search_phone_number", "false")
                            .build()) == 2, "callable name search includes alternate organization names");

            Uri strequent = ContactsContract.Contacts.CONTENT_STREQUENT_URI;
            Uri feedback = Uri.withAppendedPath(ContactsContract.DataUsageFeedback.FEEDBACK_URI,
                    Long.toString(ContentUris.parseId(phone)));
            check(provider.update(feedback, new ContentValues(), null, null) == 0 && count(provider, strequent) == 0,
                    "obsolete usage feedback ignores updates and does not change affinity");
            ContentValues stars = new ContentValues();
            stars.put("starred", 1);
            check(provider.update(ContentUris.withAppendedId(ContactsContract.Contacts.CONTENT_URI, contactId),
                    stars, null, null) == 1 && count(provider, strequent) == 1,
                    "strequent reports starred contacts");
            Uri phones = strequent.buildUpon().appendQueryParameter(ContactsContract.STREQUENT_PHONE_ONLY, "true").build();
            try (Cursor c = provider.query(phones, new String[] {"number"}, null, null, null)) {
                check(c.getCount() == 2, "phone-only strequent returns stored callable rows for starred contacts");
            }
            check(count(provider, Uri.withAppendedPath(ContactsContract.Contacts.CONTENT_URI, "frequent")) == 0,
                    "obsolete frequent list stays empty");
            sync.clear();
            check(provider.delete(ContactsContract.DataUsageFeedback.DELETE_USAGE_URI, null, null) == 1
                    && sync.equals(List.of(false)) && count(provider, strequent) == 1,
                    "usage cleanup preserves stars and avoids scheduling sync");
        } finally {
            provider.shutdown();
        }
    }

    private static long addContact(ContentProvider provider, String name, String phone, String email,
            String sip) {
        Uri raw = provider.insert(ContactsContract.RawContacts.CONTENT_URI, new ContentValues());
        long rawId = ContentUris.parseId(raw);
        addData(provider, rawId, ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE, name);
        addData(provider, rawId, ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE, phone);
        addData(provider, rawId, ContactsContract.CommonDataKinds.Email.CONTENT_ITEM_TYPE, email);
        addData(provider, rawId, ContactsContract.CommonDataKinds.SipAddress.CONTENT_ITEM_TYPE, sip);
        return rawId;
    }

    private static void addData(ContentProvider provider, long rawId, String mimetype, String data1) {
        ContentValues values = new ContentValues();
        values.put("raw_contact_id", rawId);
        values.put("mimetype", mimetype);
        values.put("data1", data1);
        provider.insert(ContactsContract.Data.CONTENT_URI, values);
    }

    private static List<String> data1Values(ContentProvider provider, Uri uri, String sortOrder) {
        List<String> values = new ArrayList<>();
        try (Cursor c = provider.query(uri, new String[] {"mimetype", "data1"}, null, null, sortOrder)) {
            while (c.moveToNext()) {
                check(ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE.equals(c.getString(0))
                                || ContactsContract.CommonDataKinds.Email.CONTENT_ITEM_TYPE.equals(c.getString(0)),
                        "contactables never returns a different data kind");
                values.add(c.getString(1));
            }
        }
        return values;
    }

    private static void testContactablesRoutes(File dbDir) throws Exception {
        ContentProvider provider = newContactsProvider(null, null, new File(dbDir, "contacts-contactables.db"));
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo info = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);
        provider.attachInfo(observerRecordingContext(provider, new ArrayList<>(), new ArrayList<>()), info);
        try {
            long alice = addContact(provider, "Alice Anderson", "+16505550101", "alice@example.invalid", "alice@sip.invalid");
            long bob = addContact(provider, "Bob Brown", "+16505550102", "bob@example.invalid", "bob@sip.invalid");
            Uri contactables = ContactsContract.CommonDataKinds.Contactables.CONTENT_URI;
            Uri filter = ContactsContract.CommonDataKinds.Contactables.CONTENT_FILTER_URI;

            check(contactables.toString().equals("content://com.android.contacts/data/contactables")
                            && filter.toString().equals("content://com.android.contacts/data/contactables/filter"),
                    "Contactables URIs are the framework constants");
            check(data1Values(provider, contactables, "data1").equals(List.of(
                            "+16505550101", "+16505550102", "alice@example.invalid", "bob@example.invalid")),
                    "contactables lists the phone and email rows of every contact and no SIP rows");
            try (Cursor c = provider.query(contactables, new String[] {"mimetype", "data1"}, null, null, null)) {
                check(c.getColumnCount() == 2 && c.getColumnName(0).equals("mimetype")
                                && c.getColumnName(1).equals("data1"), "contactables honors the projection");
            }
            check(count(provider, contactables.buildUpon().appendQueryParameter("limit", "1").build()) == 1,
                    "contactables honors the limit parameter");
            check(count(provider, contactables.buildUpon()
                    .appendQueryParameter(ContactsContract.CommonDataKinds.Contactables.VISIBLE_CONTACTS_ONLY,
                            "true").build()) == 4, "visible-contacts-only keeps contacts in the default directory");

            check(count(provider, filter) == 0 && count(provider, Uri.withAppendedPath(filter, "")) == 0,
                    "contactables filter without text returns no rows");
            check(data1Values(provider, Uri.withAppendedPath(filter, "alice@"), "data1").equals(List.of(
                            "+16505550101", "alice@example.invalid")),
                    "an email prefix returns the phone and email rows of the matching contact");
            check(data1Values(provider, Uri.withAppendedPath(filter, "Bob"), "data1").equals(List.of(
                            "+16505550102", "bob@example.invalid")),
                    "a name prefix returns the phone and email rows of the matching contact");
            check(data1Values(provider, Uri.withAppendedPath(filter, "Brown"), "data1").equals(List.of(
                            "+16505550102", "bob@example.invalid")),
                    "a later name word matches");
            check(count(provider, Uri.withAppendedPath(filter, "+1650555010")) == 4,
                    "a phone-number prefix matches every contact with that prefix");
            check(data1Values(provider, Uri.withAppendedPath(filter, "+16505550102"), "data1").equals(List.of(
                            "+16505550102", "bob@example.invalid")),
                    "a full phone number matches one contact");
            check(count(provider, Uri.withAppendedPath(filter, "sip.invalid")) == 0
                            && count(provider, Uri.withAppendedPath(filter, "bob@sip")) == 0,
                    "SIP addresses are neither matched nor returned");
            check(count(provider, Uri.withAppendedPath(filter, "zzz")) == 0,
                    "a filter that matches nothing returns no rows");
            try (Cursor c = provider.query(Uri.withAppendedPath(filter, "alice@"), null,
                    "mimetype = ?", new String[] {ContactsContract.CommonDataKinds.Email.CONTENT_ITEM_TYPE}, null)) {
                check(c.getCount() == 1, "caller selection narrows the contactables filter");
            }
            check(count(provider, filter.buildUpon().appendPath("%").build()) == 4,
                    "contactables email search keeps Android's percent wildcard semantics");
            check(data1Values(provider, filter.buildUpon().appendPath("al_ce@").build(), "data1").equals(List.of(
                            "+16505550101", "alice@example.invalid")),
                    "contactables email search keeps Android's single-character wildcard semantics");
            addData(provider, alice, ContactsContract.CommonDataKinds.Email.CONTENT_ITEM_TYPE,
                    "slash\\box@example.invalid");
            check(count(provider, filter.buildUpon().appendPath("slash\\_").build()) == 3,
                    "backslash is literal while underscore remains a wildcard for contactables email search");

            // Query-only fixture: the existing provider does not yet maintain
            // default-directory membership from group visibility changes.
            SQLiteDatabase db = (SQLiteDatabase) method(provider.getClass(), "openDatabase").invoke(provider);
            db.execSQL("UPDATE contacts SET in_default_directory = 0 WHERE _id = "
                    + "(SELECT contact_id FROM raw_contacts WHERE _id = ?)", new Object[] {bob});
            check(count(provider, contactables) == 5
                            && count(provider, contactables.buildUpon().appendQueryParameter(
                                    ContactsContract.CommonDataKinds.Contactables.VISIBLE_CONTACTS_ONLY, "true").build()) == 3
                            && count(provider, filter.buildUpon().appendPath("Bob").appendQueryParameter(
                                    ContactsContract.CommonDataKinds.Contactables.VISIBLE_CONTACTS_ONLY, "true").build()) == 0,
                    "visible-contacts-only excludes a contact outside the default directory in both routes");
        } finally {
            provider.shutdown();
        }
    }

    private static void testContactablesPhonePrefixes(File dbDir) throws Exception {
        ContentProvider provider = newContactsProvider(null, null, new File(dbDir, "contacts-contactables-phones.db"));
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo info = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);
        provider.attachInfo(observerRecordingContext(provider, new ArrayList<>(), new ArrayList<>()), info);
        try {
            long raw = addContact(provider, "National spelling", "(650) 555-0199", "number@example.invalid", "number@sip.invalid");
            ContentValues canonical = new ContentValues();
            canonical.put("data1", "(650) 555-0199");
            canonical.put("data4", "+16505550199");
            String[] selected = {Long.toString(raw), ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE};
            check(provider.update(ContactsContract.Data.CONTENT_URI, canonical,
                            "raw_contact_id = ? AND mimetype = ?", selected) == 1,
                    "phone fixture stores a valid supplied E.164 spelling independently of locale");
            try (Cursor c = provider.query(ContactsContract.Data.CONTENT_URI, new String[] {"data4"},
                    "raw_contact_id = ? AND mimetype = ?", selected, null)) {
                check(c.moveToFirst() && "+16505550199".equals(c.getString(0)),
                        "phone-prefix fixture really has a canonical number different from data1");
            }
            Uri filter = ContactsContract.CommonDataKinds.Contactables.CONTENT_FILTER_URI;
            List<String> expected = List.of("(650) 555-0199", "number@example.invalid");
            check(data1Values(provider, filter.buildUpon().appendPath("+1 (650)").build(), "data1").equals(expected),
                    "international prefix matches data4 and returns every contactable row of that contact");
            check(data1Values(provider, filter.buildUpon().appendPath("650 555").build(), "data1").equals(expected),
                    "national prefix still matches the normalized raw number");
            addContact(provider, "Vanity spelling", "1-800-FLOWERS", "vanity@example.invalid", "vanity@sip.invalid");
            check(data1Values(provider, filter.buildUpon().appendPath("1800356").build(), "data1").equals(List.of(
                            "1-800-FLOWERS", "vanity@example.invalid")),
                    "raw phone-prefix matching preserves Android keypad-letter normalization");
            addContact(provider, "Unicode digits", "٠٥٠١٢٣٤٥٦٧", "unicode@example.invalid", "unicode@sip.invalid");
            check(data1Values(provider, filter.buildUpon().appendPath("050123").build(), "data1").equals(List.of(
                            "unicode@example.invalid", "٠٥٠١٢٣٤٥٦٧")),
                    "raw phone-prefix matching preserves Android non-ASCII digit normalization");

            canonical.put("data1", "(650) 555-0200"); canonical.put("data4", "+16505550200");
            check(provider.update(ContactsContract.Data.CONTENT_URI, canonical,
                            "raw_contact_id = ? AND mimetype = ?", selected) == 1
                            && count(provider, filter.buildUpon().appendPath("+16505550199").build()) == 0
                            && count(provider, filter.buildUpon().appendPath("+16505550200").build()) == 2,
                    "phone-prefix results follow a number update without retaining earlier matches");
            check(provider.delete(ContentUris.withAppendedId(ContactsContract.RawContacts.CONTENT_URI, raw), null, null) == 1
                            && count(provider, filter.buildUpon().appendPath("+16505550200").build()) == 0,
                    "deleted contacts do not leave stale phone-prefix matches");
        } finally {
            provider.shutdown();
        }
    }

    private static void testContactablesNamesAndUpgrade(File dbDir) throws Exception {
        File dbFile = new File(dbDir, "contacts-contactables-names.db");
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo info = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);
        Locale previousLocale = Locale.getDefault();
        LocaleList previousLocales = LocaleList.getDefault();
        Uri filter = ContactsContract.CommonDataKinds.Contactables.CONTENT_FILTER_URI;
        ContentProvider provider = newContactsProvider(null, null, dbFile);
        provider.attachInfo(observerRecordingContext(provider, new ArrayList<>()), info);
        try {
            LocaleList.setDefault(new LocaleList(Locale.ENGLISH));
            long cold = addContact(provider, "Removed before indexing", "+33155550999",
                    "removed@opaque.invalid", "removed@sip.invalid");
            check(provider.delete(ContentUris.withAppendedId(ContactsContract.RawContacts.CONTENT_URI, cold), null, null) == 1,
                    "an ordinary contact can be deleted before the first Contactables filter builds its index");
            long first = addContact(provider, "Álvaro de la Cruz", "+33155550001",
                    "a@opaque.invalid", "a@sip.invalid");
            long second = addContact(provider, "Different Person", "+33155550002",
                    "b@opaque.invalid", "b@sip.invalid");
            List<String> firstRows = List.of("+33155550001", "a@opaque.invalid");
            List<String> secondRows = List.of("+33155550002", "b@opaque.invalid");
            check(data1Values(provider, filter.buildUpon().appendPath("Cruz Alv").build(), "data1").equals(firstRows),
                    "name tokens match in any order with Android primary collation");
            check(data1Values(provider, filter.buildUpon().appendPath("ALVARO").build(), "data1").equals(firstRows),
                    "name search ignores case and diacritics");
            check(count(provider, filter.buildUpon().appendPath("Cruz Different").build()) == 0,
                    "all query tokens must belong to the same contact");

            ContentValues organization = new ContentValues();
            organization.put("raw_contact_id", second);
            organization.put("mimetype", ContactsContract.CommonDataKinds.Organization.CONTENT_ITEM_TYPE);
            organization.put("data1", "Northwind");
            organization.put("data4", "Chief Engineer");
            Uri organizationUri = provider.insert(ContactsContract.Data.CONTENT_URI, organization);
            check(data1Values(provider, filter.buildUpon().appendPath("Engineer").build(), "data1").equals(secondRows)
                            && data1Values(provider, filter.buildUpon().appendPath("Chief North").build(), "data1").equals(secondRows),
                    "organization title and company contribute to one contact's name index");
            addData(provider, second, ContactsContract.CommonDataKinds.Nickname.CONTENT_ITEM_TYPE, "Jean-Luc");
            check(data1Values(provider, filter.buildUpon().appendPath("Luc Jean").build(), "data1").equals(secondRows)
                            && data1Values(provider, filter.buildUpon().appendPath("JeanLuc").build(), "data1").equals(secondRows),
                    "hyphenated nickname supports both FTS tokens and the normalized complete value");

            ContentValues phonetic = new ContentValues();
            phonetic.put("data7", "Koji");
            phonetic.put("data9", "Takeda");
            check(provider.update(ContactsContract.Data.CONTENT_URI, phonetic,
                            "raw_contact_id = ? AND mimetype = ?",
                            new String[] {Long.toString(first), ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE}) == 1,
                    "phonetic name fixture updates the real structured-name row");
            check(data1Values(provider, filter.buildUpon().appendPath("Koji Take").build(), "data1").equals(firstRows)
                            && data1Values(provider, filter.buildUpon().appendPath("TakedaKo").build(), "data1").equals(firstRows),
                    "phonetic components and their family-middle-given concatenation are indexed");

            addContact(provider, "やまもと たろう", "+33155550003", "c@opaque.invalid", "c@sip.invalid");
            check(data1Values(provider, filter.buildUpon().appendPath("yamamoto").build(), "data1").equals(List.of(
                            "+33155550003", "c@opaque.invalid")),
                    "Japanese name search uses AOSP's Romaji lookup keys");
            long explicitStyle = ContentUris.parseId(provider.insert(ContactsContract.RawContacts.CONTENT_URI, new ContentValues()));
            addData(provider, explicitStyle, ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE, "+33155550006");
            ContentValues styled = new ContentValues();
            styled.put("raw_contact_id", explicitStyle);
            styled.put("mimetype", ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE);
            styled.put("data1", "さとう");
            styled.put("data10", ContactsContract.FullNameStyle.UNDEFINED);
            Uri styledUri = provider.insert(ContactsContract.Data.CONTENT_URI, styled);
            check(count(provider, filter.buildUpon().appendPath("satou").build()) == 1,
                    "display-only insertion derives a Japanese style even when style zero was supplied");
            ContentValues components = new ContentValues();
            components.putNull("data1");
            components.put("data2", "Kim");
            components.put("data3", "Hong");
            components.put("data10", ContactsContract.FullNameStyle.KOREAN);
            check(provider.update(styledUri, components, null, null) == 1
                            && count(provider, filter.buildUpon().appendPath("Kim").build()) == 1,
                    "component-only names derive their style instead of concatenating Latin parts as Korean");
            addContact(provider, "홍길동", "+33155550004", "d@opaque.invalid", "d@sip.invalid");
            check(data1Values(provider, filter.buildUpon().appendPath("길동").build(), "data1").equals(List.of(
                            "+33155550004", "d@opaque.invalid"))
                            && count(provider, filter.buildUpon().appendPath("ㅎㄱㄷ").build()) == 2,
                    "Korean given-name and leading-consonant lookup keys match");
            addContact(provider, "王小明", "+33155550005", "e@opaque.invalid", "e@sip.invalid");
            check(count(provider, filter.buildUpon().appendPath("xiao").build()) == 0,
                    "English-only locale does not supply Chinese Pinyin lookup keys");
            LocaleList.setDefault(new LocaleList(Locale.SIMPLIFIED_CHINESE));
            check(data1Values(provider, filter.buildUpon().appendPath("xiao").build(), "data1").equals(List.of(
                            "+33155550005", "e@opaque.invalid")),
                    "changing locale rebuilds the name index with Chinese Pinyin lookup keys");
            LocaleList.setDefault(new LocaleList(Locale.ENGLISH));
            check(count(provider, filter.buildUpon().appendPath("xiao").build()) == 0,
                    "returning to the former locale removes obsolete transliteration keys");
            int ordinaryRows = count(provider, ContactsContract.CommonDataKinds.Contactables.CONTENT_URI);
            long profileRaw = ContentUris.parseId(provider.insert(ContactsContract.Profile.CONTENT_RAW_CONTACTS_URI, new ContentValues()));
            addData(provider, profileRaw, ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE, "PrivateProfileUnique");
            addData(provider, profileRaw, ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE, "+33155550777");
            check(count(provider, Uri.withAppendedPath(ContactsContract.Profile.CONTENT_URI, "data")) == 2
                            && count(provider, ContactsContract.CommonDataKinds.Contactables.CONTENT_URI) == ordinaryRows
                            && count(provider, filter.buildUpon().appendPath("PrivateProfileUnique").build()) == 0,
                    "real Profile phone/name rows stay outside ordinary Contactables and its name index");

            Uri beforeRename = filter.buildUpon().appendPath("Cruz Alv").build();
            try (Cursor deferred = provider.query(beforeRename, new String[] {"display_name"}, null, null, null)) {
                ContentValues newName = new ContentValues();
                newName.put("data1", "Beatrice Brookes");
                check(provider.update(ContactsContract.Data.CONTENT_URI, newName,
                                "raw_contact_id = ? AND mimetype = ?",
                                new String[] {Long.toString(first), ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE}) == 1,
                        "rename commits after the filtered cursor is created but before its first read");
                while (deferred.moveToNext()) {
                    check("Álvaro de la Cruz".equals(deferred.getString(0)),
                            "a deferred cursor cannot match the old FTS name against newly renamed Data rows");
                }
            }
            check(count(provider, beforeRename) == 0
                            && data1Values(provider, filter.buildUpon().appendPath("Brookes Bea").build(), "data1").equals(firstRows),
                    "name tokens and Data become visible together after the committed rename");

            ArrayList<ContentProviderOperation> rollback = new ArrayList<>();
            rollback.add(ContentProviderOperation.newUpdate(organizationUri).withValue("data4", "TransientChief").build());
            rollback.add(ContentProviderOperation.newAssertQuery(filter.buildUpon().appendPath("TransientChief").build())
                    .withExpectedCount(2).build());
            rollback.add(ContentProviderOperation.newUpdate(organizationUri).withValue("unsupported_column", "fail").build());
            rejects(IllegalArgumentException.class, () -> provider.applyBatch(rollback));
            check(count(provider, filter.buildUpon().appendPath("TransientChief").build()) == 0
                            && count(provider, filter.buildUpon().appendPath("Engineer").build()) == 2,
                    "a name-index refresh inside a failed batch rolls back with the source rows");
            ContentValues renamed = new ContentValues();
            renamed.put("data4", "Principal Architect");
            check(provider.update(organizationUri, renamed, null, null) == 1
                            && count(provider, filter.buildUpon().appendPath("Engineer").build()) == 0
                            && count(provider, filter.buildUpon().appendPath("Architect").build()) == 2,
                    "committed name edits replace the previous FTS matches");
            check(provider.delete(organizationUri, null, null) == 1
                            && count(provider, filter.buildUpon().appendPath("Architect").build()) == 0,
                    "deleting a contributing data row removes its name matches");
            check(provider.delete(ContentUris.withAppendedId(ContactsContract.RawContacts.CONTENT_URI, first), null, null) == 1
                            && count(provider, filter.buildUpon().appendPath("Brookes").build()) == 0,
                    "deleting a raw contact removes the aggregate's name-index entry");
        } finally {
            provider.shutdown();
            LocaleList.setDefault(previousLocales);
            Locale.setDefault(previousLocale);
        }

        // An isolated version-1 fixture: retain all real contact data and the
        // original schema, removing only the version-2 derived index objects.
        try (SQLiteDatabase db = SQLiteDatabase.openDatabase(dbFile.getAbsolutePath(), null, SQLiteDatabase.OPEN_READWRITE)) {
            ArrayList<String> triggers = new ArrayList<>();
            try (Cursor c = db.rawQuery("SELECT name FROM sqlite_master WHERE type = 'trigger'"
                    + " AND name GLOB 'contactables_name_*'", null)) {
                while (c.moveToNext()) triggers.add(c.getString(0));
            }
            for (String trigger : triggers) db.execSQL("DROP TRIGGER " + trigger);
            db.execSQL("DROP TABLE contactables_name_index");
            db.execSQL("DROP TABLE contactables_name_dirty");
            db.execSQL("DROP TABLE contactables_name_metadata");
            db.setVersion(1);
        }
        ContentProvider upgraded = newContactsProvider(null, null, dbFile);
        upgraded.attachInfo(observerRecordingContext(upgraded, new ArrayList<>()), info);
        try {
            check(data1Values(upgraded, filter.buildUpon().appendPath("Person Different").build(), "data1").equals(List.of(
                            "+33155550002", "b@opaque.invalid")),
                    "schema upgrade builds the index from existing data without changing contactable rows");
            SQLiteDatabase db = (SQLiteDatabase) method(upgraded.getClass(), "openDatabase").invoke(upgraded);
            check(db.getVersion() == 2, "version-1 Contacts database upgrades to the name-index schema");
        } finally {
            upgraded.shutdown();
        }
    }

    private static void testOrdinaryThumbnails(File dbDir) throws Exception {
        ContentProvider provider = newContactsProvider(
                null, null, new File(dbDir, "contacts-thumbnails.db"));
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo info = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);
        provider.attachInfo(observerRecordingContext(provider, new ArrayList<>(), new ArrayList<>()), info);
        try {
            long[] ids = new long[2];
            String[] keys = new String[2];
            byte[][] photos = new byte[2][];
            for (int i = 0; i < ids.length; i++) {
                Uri raw = provider.insert(ContactsContract.RawContacts.CONTENT_URI, new ContentValues());
                try (Cursor c = provider.query(raw, new String[] {"contact_id"}, null, null, null)) {
                    check(c.moveToFirst(), "thumbnail fixture resolves its contact");
                    ids[i] = c.getLong(0);
                }
                Uri contact = ContentUris.withAppendedId(ContactsContract.Contacts.CONTENT_URI, ids[i]);
                try (Cursor c = provider.query(contact, new String[] {"lookup"}, null, null, null)) {
                    check(c.moveToFirst(), "thumbnail fixture reads its genuine lookup key");
                    keys[i] = c.getString(0);
                }
                Bitmap bitmap = Bitmap.createBitmap(12, 10, Bitmap.Config.ARGB_8888);
                ByteArrayOutputStream encoded = new ByteArrayOutputStream();
                try {
                    bitmap.eraseColor(i == 0 ? 0xff4d7f21 : 0xff941030);
                    check(bitmap.compress(Bitmap.CompressFormat.JPEG, 90, encoded),
                            "encode a distinct contact JPEG");
                } finally {
                    bitmap.recycle();
                }
                photos[i] = encoded.toByteArray();
                ContentValues photo = new ContentValues();
                photo.put("raw_contact_id", ContentUris.parseId(raw));
                photo.put("mimetype", ContactsContract.CommonDataKinds.Photo.CONTENT_ITEM_TYPE);
                photo.put("data15", photos[i]);
                provider.insert(ContactsContract.Data.CONTENT_URI, photo);
                try (Cursor c = provider.query(contact, new String[] {"photo_thumb_uri", "photo_uri"},
                        null, null, null)) {
                    String expected = Uri.withAppendedPath(contact, "photo").toString();
                    check(c.moveToFirst() && expected.equals(c.getString(0)) && expected.equals(c.getString(1)),
                            "ordinary contact metadata points to its stored thumbnail");
                }
            }
            Uri key = Uri.withAppendedPath(ContactsContract.Contacts.CONTENT_LOOKUP_URI, keys[0]);
            Uri exact = Uri.withAppendedPath(key, "photo");
            Uri staleId = Uri.withAppendedPath(ContentUris.withAppendedId(key, ids[1]), "photo");
            Uri missing = Uri.withAppendedPath(
                    Uri.withAppendedPath(ContactsContract.Contacts.CONTENT_LOOKUP_URI, "missing"), "photo");
            check(count(provider, exact) == 1 && "image/jpeg".equals(provider.getType(exact))
                            && Arrays.equals(profileAsset(provider, exact), photos[0]),
                    "thumbnail cursor and asset expose only the contact located by the lookup key");
            check(count(provider, staleId) == 1 && Arrays.equals(profileAsset(provider, staleId), photos[0]),
                    "stale numeric lookup ID cannot pick another contact's thumbnail");
            check(count(provider, missing) == 0, "missing lookup key cannot read unrelated thumbnails");
            rejects(FileNotFoundException.class, () -> provider.openAssetFile(missing, "r"));
        } finally {
            provider.shutdown();
        }
    }

    private static void testFreshSchemaAndPersistence(File dbDir) throws Exception {
        File dbFile = new File(dbDir, "contacts-reopen.db");
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo info = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);
        long dataId;
        ContentProvider initial = newContactsProvider(null, null, dbFile);
        initial.attachInfo(observerRecordingContext(initial, new ArrayList<>()), info);
        try {
            Uri raw = initial.insert(ContactsContract.RawContacts.CONTENT_URI, new ContentValues());
            ContentValues phone = new ContentValues();
            phone.put(ContactsContract.Data.RAW_CONTACT_ID, ContentUris.parseId(raw));
            phone.put(ContactsContract.Data.MIMETYPE,
                    ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE);
            phone.put(ContactsContract.CommonDataKinds.Phone.NUMBER, "+972 50-234-5678");
            dataId = ContentUris.parseId(initial.insert(ContactsContract.Data.CONTENT_URI, phone));
        } finally {
            initial.shutdown();
        }
        try (SQLiteDatabase db = SQLiteDatabase.openDatabase(
                dbFile.getAbsolutePath(), null, SQLiteDatabase.OPEN_READONLY)) {
            check(db.getVersion() == 2, "Fresh Contacts schema includes the Contactables name index");
        }
        ContentProvider reopened = newContactsProvider(null, null, dbFile);
        reopened.attachInfo(observerRecordingContext(reopened, new ArrayList<>()), info);
        try {
            Uri item = ContentUris.withAppendedId(ContactsContract.Data.CONTENT_URI, dataId);
            try (Cursor c = reopened.query(item,
                    new String[] {ContactsContract.CommonDataKinds.Phone.NORMALIZED_NUMBER},
                    null, null, null)) {
                check(c != null && c.moveToFirst() && "+972502345678".equals(c.getString(0)),
                        "Contacts database preserves normalized data after reopen");
            }
        } finally {
            reopened.shutdown();
        }
    }

    private static void testProfileNamespaceAndLifecycle(File dbDir) throws Exception {
        File dbFile = new File(dbDir, "contacts-profile.db");
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo info = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);
        ContentProvider provider = newContactsProvider(null, null, dbFile);
        provider.attachInfo(observerRecordingContext(provider, new ArrayList<>()), info);
        Uri profile = ContactsContract.Profile.CONTENT_URI;
        Uri profileRaws = ContactsContract.Profile.CONTENT_RAW_CONTACTS_URI;
        Uri profileData = Uri.withAppendedPath(profile, "data");
        Uri ordinaryRaws = ContactsContract.RawContacts.CONTENT_URI;
        String[] ids = { "_id" };
        long aggregateId;
        try {
            check(count(provider, profile) == 0, "A new database has no profile");
            rejects(UnsupportedOperationException.class, () -> provider.insert(profile, new ContentValues()));
            Uri first = provider.insert(profileRaws, new ContentValues());
            ContentValues account = new ContentValues();
            account.put("account_name", "profile@example.test");
            account.put("account_type", "fixture.contacts");
            Uri second = provider.insert(profileRaws, account);
            long firstId = ContentUris.parseId(first);
            long secondId = ContentUris.parseId(second);
            check(ContactsContract.isProfileId(firstId) && secondId > firstId,
                    "Profile raw contacts have increasing profile IDs");

            try (Cursor c = provider.query(profile, new String[] { "_id", "lookup", "is_user_profile" },
                    null, null, null)) {
                check(c.getCount() == 1 && c.moveToFirst(), "Two accounts contribute to one Profile contact");
                aggregateId = c.getLong(0);
                check(ContactsContract.isProfileId(aggregateId) && "profile".equals(c.getString(1))
                                && c.getInt(2) == 1,
                        "Profile has the Android ID range, lookup key and profile flag");
            }
            try (Cursor c = provider.query(profileRaws, new String[] { "contact_id", "raw_contact_is_user_profile" },
                    null, null, "_id")) {
                check(c.getCount() == 2 && c.moveToFirst() && c.getLong(0) == aggregateId && c.getInt(1) == 1
                                && c.moveToNext() && c.getLong(0) == aggregateId && c.getInt(1) == 1,
                        "Both account raws have the same profile parent");
            }
            Uri ordinary = provider.insert(ordinaryRaws, new ContentValues());
            check(!ContactsContract.isProfileId(ContentUris.parseId(ordinary)) && count(provider, ordinaryRaws) == 1
                            && count(provider, ContactsContract.Contacts.CONTENT_URI) == 1,
                    "Ordinary IDs and collections exclude Profile after allocating high IDs");
            check(count(provider, first) == 1 && count(provider, ContentUris.withAppendedId(ordinaryRaws, secondId)) == 1,
                    "Explicit profile raw and ordinary URI targeting a Profile ID both resolve");
            check(count(provider, ContentUris.withAppendedId(profileRaws, ContentUris.parseId(ordinary))) == 0,
                    "An explicit Profile URI cannot reach an ordinary contact");

            ContentValues name = new ContentValues();
            name.put("mimetype", ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE);
            name.put("data1", "Profile Only");
            Uri nested = Uri.withAppendedPath(first, "data");
            Uri nameUri = provider.insert(nested, name);
            long dataId = ContentUris.parseId(nameUri);
            check(ContactsContract.isProfileId(dataId) && count(provider, nested) == 1
                            && count(provider, ContentUris.withAppendedId(profileData, dataId)) == 1
                            && count(provider, ContentUris.withAppendedId(ContactsContract.Data.CONTENT_URI, dataId)) == 1
                            && count(provider, ContactsContract.Data.CONTENT_URI) == 0,
                    "Profile data is addressable by path or high ID and excluded from ordinary collections");
            check(count(provider, Uri.withAppendedPath(profile, "entities")) == 2
                            && count(provider, Uri.withAppendedPath(first, "entity")) == 1
                            && count(provider, Uri.withAppendedPath(profile, "raw_contact_entities")) == 2,
                    "Profile entity views expose every contributor, including the raw without data");
            ContentValues update = new ContentValues();
            update.put("data1", "Changed Profile");
            check(provider.update(nested, update, "_id = ?", new String[] {Long.toString(dataId)}) == 1,
                    "Updating through a raw Profile data URI respects its bound scope");
            Uri aggregate = ContentUris.withAppendedId(ContactsContract.Contacts.CONTENT_URI, aggregateId);
            try (Cursor c = provider.query(aggregate, new String[] { "display_name" }, null, null, null)) {
                check(c.moveToFirst() && "Changed Profile".equals(c.getString(0)),
                        "Aggregate Profile reflects the data mutation through its high-ID alias");
            }
            Uri profileLookup = Uri.withAppendedPath(ContactsContract.Contacts.CONTENT_LOOKUP_URI, "profile");
            check(count(provider, profileLookup) == 1,
                    "Android Profile lookup key resolves the Profile aggregate");
            check(count(provider, ContentUris.withAppendedId(profileLookup, ContentUris.parseId(ordinary))) == 0,
                    "An explicitly ordinary lookup ID takes precedence over the Profile lookup key");
            check(ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE.equals(
                            provider.getType(ContentUris.withAppendedId(profileData, dataId))),
                    "Profile data item advertises its stored MIME type");
            rejects(UnsupportedOperationException.class, () -> provider.delete(profile, null, null));
            check(provider.delete(first, null, null) == 1, "Delete the local raw as a Profile contributor");
            try (Cursor c = provider.query(profile, new String[] { "_id", "name_raw_contact_id", "display_name" },
                    null, null, null)) {
                check(c.moveToFirst() && c.getLong(0) == aggregateId && c.getLong(1) == secondId && c.isNull(2),
                        "Removing one contributor keeps the same aggregate and recomputes derived fields");
            }
            check(provider.delete(second, null, null) == 1 && count(provider, profile) == 0,
                    "Deleting the last contributor removes the Profile aggregate");
            Uri syncSecond = second.buildUpon()
                    .appendQueryParameter(ContactsContract.CALLER_IS_SYNCADAPTER, "true").build();
            try (Cursor c = provider.query(syncSecond, new String[] { "deleted", "contact_id" }, null, null, null)) {
                check(c.moveToFirst() && c.getInt(0) == 1 && c.isNull(1),
                        "Profile account tombstone stays in its namespace for its sync adapter");
            }
            check(count(provider, ContactsContract.DeletedContacts.CONTENT_URI) == 0,
                    "Ordinary deletion log never exposes the deleted Profile ID");
        } finally {
            provider.shutdown();
        }

        ContentProvider reopened = newContactsProvider(null, null, dbFile);
        reopened.attachInfo(observerRecordingContext(reopened, new ArrayList<>()), info);
        try {
            reopened.insert(profileRaws, new ContentValues());
            try (Cursor c = reopened.query(profile, ids, null, null, null)) {
                check(c.moveToFirst() && c.getLong(0) > aggregateId,
                        "A recreated Profile does not reuse its deleted ID after reopening");
            }
            check(!ContactsContract.isProfileId(ContentUris.parseId(reopened.insert(ordinaryRaws, new ContentValues()))),
                    "Ordinary allocation resumes in its own range after reopening");
            try (Cursor c = reopened.query(profile, ids, null, null, null)) {
                check(c.moveToFirst() && reopened.delete(ContentUris.withAppendedId(
                                ContactsContract.Contacts.CONTENT_URI, c.getLong(0)), null, null) == 1,
                        "The numeric high-ID contact route handles delete like Android");
            }
        } finally {
            reopened.shutdown();
        }
    }

    private static void testProfileAssetsAndSyncState(File directory) throws Exception {
        File database = new File(directory, "contacts-profile-assets.db");
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo info = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);
        ContentProvider provider = newContactsProvider(null, null, database);
        List<Intent> broadcasts = Collections.synchronizedList(new ArrayList<>());
        List<Boolean> syncRequests = Collections.synchronizedList(new ArrayList<>());
        provider.attachInfo(observerRecordingContext(provider,
                Collections.synchronizedList(new ArrayList<>()), syncRequests, broadcasts), info);
        Uri profile = ContactsContract.Profile.CONTENT_URI;
        Uri vcard = ContactsContract.Profile.CONTENT_VCARD_URI;
        Uri thumbnail = Uri.withAppendedPath(profile, "photo");
        Uri display = Uri.withAppendedPath(profile, "display_photo");
        try {
            rejects(FileNotFoundException.class, () -> provider.openAssetFile(vcard, "r"));
            Uri raw = provider.insert(ContactsContract.Profile.CONTENT_RAW_CONTACTS_URI, new ContentValues());
            check(broadcasts.size() == 2 && ContactsContract.Intents.ACTION_PROFILE_CHANGED.equals(
                            broadcasts.get(0).getAction()) && broadcasts.get(0).getPackage() == null
                            && ContactsContract.Intents.ACTION_PROFILE_CHANGED.equals(broadcasts.get(1).getAction())
                            && "com.android.settings".equals(broadcasts.get(1).getPackage()),
                    "A committed Profile change notifies Contacts readers and the dedicated Settings receiver");
            provider.insert(ContactsContract.RawContacts.CONTENT_URI, new ContentValues());
            check(broadcasts.size() == 2, "An ordinary mutation does not broadcast a Profile change");
            int beforeRollback = broadcasts.size();
            ArrayList<ContentProviderOperation> abort = new ArrayList<>();
            abort.add(ContentProviderOperation.newUpdate(profile)
                    .withValue("starred", 1).withExpectedCount(1).build());
            abort.add(ContentProviderOperation.newAssertQuery(profile).withExpectedCount(0).build());
            rejects(OperationApplicationException.class, () -> provider.applyBatch(abort));
            check(broadcasts.size() == beforeRollback, "A failed batch does not announce a Profile change");

            Uri rawData = Uri.withAppendedPath(raw, "data");
            ContentValues name = new ContentValues();
            name.put("mimetype", ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE);
            name.put("data1", "שם; משפחה");
            name.put("data2", "שם");
            name.put("data3", "משפחה");
            provider.insert(rawData, name);
            ContentValues phone = new ContentValues();
            phone.put("mimetype", ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE);
            phone.put("data1", "+972501234567");
            phone.put("data2", ContactsContract.CommonDataKinds.Phone.TYPE_MOBILE);
            provider.insert(rawData, phone);
            ContentValues sip = new ContentValues();
            sip.put("mimetype", ContactsContract.CommonDataKinds.SipAddress.CONTENT_ITEM_TYPE);
            sip.put("data1", "profile@example.test");
            provider.insert(rawData, sip);
            check(ContactsContract.Contacts.CONTENT_VCARD_TYPE.equals(provider.getType(vcard)),
                    "Profile vCard advertises the Android MIME type");
            try (Cursor c = provider.query(vcard, new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE},
                    null, null, null)) {
                check(c.moveToFirst() && "שם; משפחה.vcf".equals(c.getString(0)) && c.isNull(1),
                        "Profile vCard exposes the display filename before opening");
            }
            String card = new String(profileAsset(provider, vcard), StandardCharsets.UTF_8);
            check(card.startsWith("BEGIN:VCARD\r\nVERSION:3.0\r\n") && card.endsWith("END:VCARD\r\n")
                            && card.contains("FN:שם\\; משפחה\r\n") && card.contains("N:משפחה;שם;;;\r\n")
                            && card.contains("TEL;TYPE=CELL:+972501234567\r\n")
                            && card.contains("IMPP:sip:profile@example.test\r\n"),
                    "Profile vCard contains real UTF-8 contact data with escaped punctuation");

            Uri lookupCard = Uri.withAppendedPath(ContactsContract.Contacts.CONTENT_VCARD_URI, "profile");
            check(Arrays.equals(profileAsset(provider, lookupCard), profileAsset(provider, vcard)),
                    "Contacts lookup form exports the same Profile vCard");
            int beforeSyncState = syncRequests.size();
            Uri sync = ContactsContract.ProfileSyncState.CONTENT_URI;
            ContentValues state = new ContentValues();
            state.put("account_name", "profile@example.test");
            state.put("account_type", "fixture.contacts");
            state.put("data", new byte[] {1, 2, 3});
            Uri stateUri = provider.insert(sync, state);
            state.put("data", new byte[] {4, 5});
            check(stateUri.equals(provider.insert(sync, state)) && count(provider, sync) == 1,
                    "Profile SyncState upserts account data with a stable row URI");
            try (Cursor c = provider.query(stateUri, new String[] {"data"}, null, null, null)) {
                check(c.moveToFirst() && Arrays.equals(c.getBlob(0), new byte[] {4, 5}),
                        "Profile sync state reads back its actual updated data");
            }
            check(provider.delete(stateUri, null, null) == 1 && count(provider, sync) == 0,
                    "Profile sync state can be removed by its returned row URI");
            check(syncRequests.subList(beforeSyncState, syncRequests.size()).equals(List.of(false, false, false)),
                    "SyncState changes do not trigger a new network sync");

            rejects(FileNotFoundException.class, () -> provider.openAssetFile(display, "r"));
            Uri upload = Uri.withAppendedPath(raw, "display_photo");
            ByteArrayOutputStream encoded = new ByteArrayOutputStream();
            Bitmap original = Bitmap.createBitmap(240, 160, Bitmap.Config.ARGB_8888);
            try {
                original.eraseColor(0xff4d7f21);
                check(original.compress(Bitmap.CompressFormat.PNG, 100, encoded), "Created a real photo fixture");
            } finally {
                original.recycle();
            }
            try (AssetFileDescriptor descriptor = provider.openAssetFile(upload, "w");
                    OutputStream out = descriptor.createOutputStream()) {
                encoded.writeTo(out);
            }
            long started = System.nanoTime();
            byte[] large = null;
            while (large == null && System.nanoTime() - started < 5_000_000_000L) {
                try {
                    large = profileAsset(provider, display);
                } catch (FileNotFoundException pending) {
                    Thread.sleep(20);
                }
            }
            check(large != null, "Closing the Profile upload stores a display photo");
            byte[] small = profileAsset(provider, thumbnail);
            BitmapFactory.Options bounds = new BitmapFactory.Options();
            bounds.inJustDecodeBounds = true;
            BitmapFactory.decodeByteArray(large, 0, large.length, bounds);
            check(bounds.outWidth == 240 && bounds.outHeight == 160, "Display photo retains actual larger dimensions");
            BitmapFactory.decodeByteArray(small, 0, small.length, bounds);
            check(bounds.outWidth == 96 && bounds.outHeight == 64, "Thumbnail is scaled from the uploaded photo");
            try (Cursor c = provider.query(profile, new String[] {"photo_uri", "photo_thumb_uri", "photo_file_id"},
                    null, null, null)) {
                check(c.moveToFirst() && ContactsContract.isProfileId(c.getLong(2))
                                && Arrays.equals(profileAsset(provider, Uri.parse(c.getString(0))), large)
                                && Arrays.equals(profileAsset(provider, Uri.parse(c.getString(1))), small),
                        "Profile thumbnail and display metadata resolve the actual distinct photo assets");
            }
            String withPhoto = new String(profileAsset(provider, vcard), StandardCharsets.UTF_8);
            String withoutPhoto = new String(profileAsset(provider,
                    vcard.buildUpon().appendQueryParameter("no_photo", "true").build()), StandardCharsets.UTF_8);
            check(withPhoto.contains("PHOTO;ENCODING=b;TYPE=JPEG:") && !withoutPhoto.contains("PHOTO;"),
                    "vCard exports its real photo and honors the no-photo parameter");
            long photoId;
            try (Cursor c = provider.query(thumbnail, new String[] {"_id", "is_primary", "data14"},
                    null, null, null)) {
                check(c.moveToFirst() && c.getInt(1) == 1 && c.getLong(0) == c.getLong(2),
                        "Uploaded primary photo Data row exposes the real display file ID");
                photoId = c.getLong(0);
            }
            ContentValues replacement = new ContentValues();
            replacement.put("data15", encoded.toByteArray());
            check(provider.update(ContentUris.withAppendedId(ContactsContract.Data.CONTENT_URI, photoId),
                    replacement, null, null) == 1, "An app can replace the thumbnail using the Photo Data row");
            check(profileAsset(provider, thumbnail).length > 0,
                    "Direct Photo Data replacement stores a real thumbnail");
            rejects(FileNotFoundException.class, () -> provider.openAssetFile(display, "r"));
        } finally {
            provider.shutdown();
        }
    }

    private static void testProfileStatusUpdates(File directory) throws Exception {
        File database = new File(directory, "contacts-profile-status.db");
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo info = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);
        Uri profile = ContactsContract.Profile.CONTENT_URI;
        Uri status = ContactsContract.StatusUpdates.PROFILE_CONTENT_URI;
        String dataKey = ContactsContract.StatusUpdates.DATA_ID;
        String presence = ContactsContract.StatusUpdates.PRESENCE;
        String message = ContactsContract.StatusUpdates.STATUS;
        String timestamp = ContactsContract.StatusUpdates.STATUS_TIMESTAMP;
        ContentProvider provider = newContactsProvider(null, null, database);
        List<Boolean> sync = new ArrayList<>();
        provider.attachInfo(observerRecordingContext(provider, new ArrayList<>(), sync), info);
        Uri latest;
        long secondId;
        try {
            Uri raw = provider.insert(ContactsContract.Profile.CONTENT_RAW_CONTACTS_URI, new ContentValues());
            Uri ordinary = provider.insert(ContactsContract.RawContacts.CONTENT_URI, new ContentValues());
            ContentValues im = new ContentValues();
            im.put("mimetype", ContactsContract.CommonDataKinds.Im.CONTENT_ITEM_TYPE);
            im.put("data1", "profile-im");
            im.put("data5", ContactsContract.CommonDataKinds.Im.PROTOCOL_JABBER);
            long ordinaryId = ContentUris.parseId(provider.insert(Uri.withAppendedPath(ordinary, "data"), im));
            Uri profileData = Uri.withAppendedPath(raw, "data");
            long firstId = ContentUris.parseId(provider.insert(profileData, im));
            im.put("data1", "profile-second");
            Uri dataUri = provider.insert(profileData, im);
            secondId = ContentUris.parseId(dataUri);

            check(ContactsContract.StatusUpdates.CONTENT_TYPE.equals(provider.getType(status)),
                    "Profile status has the Android collection MIME type");
            ContentValues first = new ContentValues();
            first.put(dataKey, ordinaryId);
            first.put(message, "Must not attach to an ordinary contact");
            check(provider.insert(status, first) == null, "Profile status cannot target ordinary Contacts data");

            int beforeStatus = sync.size();
            first.remove(dataKey);
            first.put(ContactsContract.StatusUpdates.IM_HANDLE, "profile-im");
            first.put(ContactsContract.StatusUpdates.PROTOCOL, ContactsContract.CommonDataKinds.Im.PROTOCOL_JABBER);
            first.put(presence, ContactsContract.StatusUpdates.AVAILABLE);
            first.put(message, "First status");
            first.put(timestamp, 100L);
            Uri firstStatus = provider.insert(status, first);
            check(ContentUris.parseId(firstStatus) == firstId, "IM lookup attaches status to its Profile data row");
            check(ContactsContract.StatusUpdates.CONTENT_ITEM_TYPE.equals(provider.getType(firstStatus)),
                    "Profile status item advertises its MIME type");

            ContentValues second = new ContentValues();
            second.put(dataKey, secondId);
            second.put(ContactsContract.StatusUpdates.PROTOCOL, ContactsContract.CommonDataKinds.Im.PROTOCOL_JABBER);
            second.put(presence, ContactsContract.StatusUpdates.AWAY);
            second.put(message, "Most recent status");
            second.put(timestamp, 200L);
            second.put(ContactsContract.StatusUpdates.CHAT_CAPABILITY, ContactsContract.StatusUpdates.CAPABILITY_HAS_VIDEO);
            latest = provider.insert(status, second);
            check(ContentUris.parseId(latest) == secondId, "Explicit Data ID targets a second Profile status");
            Uri generic = ContentUris.withAppendedId(ContactsContract.StatusUpdates.CONTENT_URI, secondId);
            try (Cursor c = provider.query(generic, new String[] {dataKey, presence, message}, null, null, null)) {
                check(c.moveToFirst() && c.getLong(0) == secondId
                                && c.getInt(1) == ContactsContract.StatusUpdates.AWAY
                                && "Most recent status".equals(c.getString(2)),
                        "High-ID StatusUpdates item routes to its Profile data");
            }
            try (Cursor c = provider.query(dataUri, new String[] {presence, message, "contact_presence", "contact_status"},
                    null, null, null)) {
                check(c.moveToFirst() && c.getInt(0) == ContactsContract.StatusUpdates.AWAY
                                && "Most recent status".equals(c.getString(1))
                                && c.getInt(2) == ContactsContract.StatusUpdates.AVAILABLE
                                && "Most recent status".equals(c.getString(3)),
                        "Profile Data exposes its status and the independent aggregate presence winner");
            }
            ContentValues update = new ContentValues();
            update.put(message, "Edited status");
            check(provider.update(status, update, dataKey + " = ?", new String[] {Long.toString(secondId)}) == 1,
                    "Bound selection updates only the requested Profile status");
            check(provider.delete(firstStatus, null, null) == 1, "Deleting the first status removes its presence");
            try (Cursor c = provider.query(profile,
                    new String[] {"contact_presence", "contact_chat_capability", "contact_status", "contact_status_ts"},
                    null, null, null)) {
                check(c.moveToFirst() && c.getInt(0) == ContactsContract.StatusUpdates.AWAY
                                && c.getInt(1) == ContactsContract.StatusUpdates.CAPABILITY_HAS_VIDEO
                                && "Edited status".equals(c.getString(2)) && c.getLong(3) == 200L,
                        "Profile aggregates fall back to the remaining status and its chat capability");
            }
            check(sync.subList(beforeStatus, sync.size()).equals(List.of(false, false, false, false)),
                    "Status and presence changes do not request account synchronization");
        } finally {
            provider.shutdown();
        }

        ContentProvider reopened = newContactsProvider(null, null, database);
        reopened.attachInfo(observerRecordingContext(reopened, new ArrayList<>()), info);
        try {
            try (Cursor c = reopened.query(latest, new String[] {presence, message}, null, null, null)) {
                check(c.moveToFirst() && c.isNull(0) && "Edited status".equals(c.getString(1)),
                        "Status text persists while presence resets on database reopen");
            }
            Uri target = ContentUris.withAppendedId(ContactsContract.Data.CONTENT_URI, secondId);
            check(reopened.delete(target, null, null) == 1 && count(reopened, latest) == 0,
                    "Removing Data also removes its associated Profile status");
            try (Cursor c = reopened.query(profile, new String[] {"contact_presence", "contact_status"},
                    null, null, null)) {
                check(c.moveToFirst() && c.isNull(0) && c.isNull(1), "Profile does not expose stale status after deletion");
            }
        } finally {
            reopened.shutdown();
        }
    }

    private static byte[] profileAsset(ContentProvider provider, Uri uri) throws Exception {
        try (AssetFileDescriptor descriptor = provider.openAssetFile(uri, "r");
                InputStream stream = descriptor.createInputStream()) {
            return stream.readAllBytes();
        }
    }

    private static int count(ContentProvider provider, Uri uri) {
        try (Cursor c = provider.query(uri, null, null, null, null)) {
            return c == null ? 0 : c.getCount();
        }
    }

    private static void testApplyBatchAndSyncAdapterSemantics(File dbDir) throws Exception {
        File dbFile = new File(dbDir, "contacts-batch-sync.db");
        List<Uri> notifications = new ArrayList<>();
        List<Boolean> syncRequests = new ArrayList<>();
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        ProviderInfo attachedInfo = (ProviderInfo) method(support, "contactsProviderInfo").invoke(null);
        ContentProvider provider = newContactsProvider(null, null, dbFile);
        provider.attachInfo(observerRecordingContext(provider, notifications, syncRequests), attachedInfo);
        try {
            // Successful applyBatch commits atomically and emits ONE coalesced notification
            ArrayList<ContentProviderOperation> okBatch = new ArrayList<>();
            Uri syncRawUri = ContactsContract.RawContacts.CONTENT_URI.buildUpon()
                    .appendQueryParameter(ContactsContract.CALLER_IS_SYNCADAPTER, "true")
                    .build();
            okBatch.add(ContentProviderOperation.newInsert(syncRawUri)
                    .withValue(ContactsContract.RawContacts.ACCOUNT_TYPE, "com.example.sync")
                    .withValue(ContactsContract.RawContacts.ACCOUNT_NAME, "sync@example.org")
                    .withValue(ContactsContract.RawContacts.SOURCE_ID, "srv-42")
                    .build());
            okBatch.add(ContentProviderOperation.newInsert(ContactsContract.Data.CONTENT_URI.buildUpon()
                    .appendQueryParameter(ContactsContract.CALLER_IS_SYNCADAPTER, "true").build())
                    .withValueBackReference(ContactsContract.Data.RAW_CONTACT_ID, 0)
                    .withValue(ContactsContract.Data.MIMETYPE, ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE)
                    .withValue(ContactsContract.CommonDataKinds.StructuredName.DISPLAY_NAME, "Sync Alice")
                    .build());
            okBatch.add(ContentProviderOperation.newInsert(ContactsContract.Data.CONTENT_URI.buildUpon()
                    .appendQueryParameter(ContactsContract.CALLER_IS_SYNCADAPTER, "true").build())
                    .withValueBackReference(ContactsContract.Data.RAW_CONTACT_ID, 0)
                    .withValue(ContactsContract.Data.MIMETYPE, ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE)
                    .withValue(ContactsContract.CommonDataKinds.Phone.NUMBER, "052-9998877")
                    .build());
            ContentProviderResult[] res = provider.applyBatch(okBatch);
            check(res.length == 3 && res[0].uri != null && res[1].uri != null && res[2].uri != null,
                    "applyBatch commits 3 linked ops");
            check(notifications.size() == 1,
                    "applyBatch emits exactly 1 coalesced notification, got " + notifications.size());
            check(syncRequests.equals(List.of(false)), "Sync-only batch does not request network sync");

            long rawId = ContentUris.parseId(res[0].uri);
            try (Cursor c = provider.query(syncRawUri,
                    new String[] { ContactsContract.RawContacts._ID, ContactsContract.RawContacts.DIRTY,
                            ContactsContract.RawContacts.VERSION, ContactsContract.RawContacts.DELETED },
                    "_id = ?", new String[] { Long.toString(rawId) }, null)) {
                check(c != null && c.moveToFirst() && c.getInt(1) == 0 && c.getInt(2) == 1 && c.getInt(3) == 0,
                        "SyncAdapter insert leaves dirty=0, version=1, deleted=0");
            }

            // Failed applyBatch rolls back completely and emits ZERO notifications
            notifications.clear();
            ArrayList<ContentProviderOperation> failBatch = new ArrayList<>();
            failBatch.add(ContentProviderOperation.newInsert(ContactsContract.RawContacts.CONTENT_URI)
                    .withValue(ContactsContract.RawContacts.ACCOUNT_NAME, "should-rollback")
                    .withValue(ContactsContract.RawContacts.ACCOUNT_TYPE, "com.example.sync")
                    .build());
            // Op 1 lacks required mimetype -> IllegalArgumentException inside batch
            failBatch.add(ContentProviderOperation.newInsert(ContactsContract.Data.CONTENT_URI)
                    .withValueBackReference(ContactsContract.Data.RAW_CONTACT_ID, 0)
                    .build());
            rejects(IllegalArgumentException.class, () -> provider.applyBatch(failBatch));
            check(notifications.isEmpty(), "Failed applyBatch emits ZERO notifications");
            try (Cursor c = provider.query(ContactsContract.RawContacts.CONTENT_URI,
                    new String[] { ContactsContract.RawContacts._ID },
                    "account_name = ?", new String[] { "should-rollback" }, null)) {
                check(c != null && c.getCount() == 0, "Failed applyBatch rolls back earlier insert");
            }

            // Normal Data update sets dirty=1 and increments version
            Uri normalPhoneItem = ContentUris.withAppendedId(
                    ContactsContract.Data.CONTENT_URI, ContentUris.parseId(res[2].uri));
            ContentValues phoneUp = new ContentValues();
            phoneUp.put(ContactsContract.CommonDataKinds.Phone.NUMBER, "+972 52-234-1111");
            String mimeSelection = ContactsContract.Data.RAW_CONTACT_ID + " = ? AND "
                    + ContactsContract.Data.MIMETYPE + " = ?";
            String[] phoneArgs = {Long.toString(rawId),
                    ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE};
            check(provider.update(ContactsContract.Data.CONTENT_URI, phoneUp,
                    mimeSelection, phoneArgs) == 1, "Data update accepts MIME and raw contact columns");
            try (Cursor c = provider.query(normalPhoneItem,
                    new String[] { ContactsContract.CommonDataKinds.Phone.NORMALIZED_NUMBER }, null, null, null)) {
                check(c != null && c.moveToFirst() && "+972522341111".equals(c.getString(0)),
                        "Update phone recomputes data4 normalized_number");
            }
            try (Cursor c = provider.query(syncRawUri,
                    new String[] { ContactsContract.RawContacts.DIRTY, ContactsContract.RawContacts.VERSION },
                    "_id = ?", new String[] { Long.toString(rawId) }, null)) {
                check(c != null && c.moveToFirst() && c.getInt(0) == 1 && c.getInt(1) == 2,
                        "Normal edit marks raw_contact dirty=1 and increments version");
            }

            // Delete through the same public Data projection on a separate local raw contact.
            Uri local = provider.insert(ContactsContract.RawContacts.CONTENT_URI, new ContentValues());
            long localId = ContentUris.parseId(local);
            ContentValues localPhone = new ContentValues(phoneUp);
            localPhone.put(ContactsContract.Data.RAW_CONTACT_ID, localId);
            localPhone.put(ContactsContract.Data.MIMETYPE,
                    ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE);
            provider.insert(ContactsContract.Data.CONTENT_URI, localPhone);
            check(provider.delete(ContactsContract.Data.CONTENT_URI, mimeSelection,
                    new String[] {Long.toString(localId), phoneArgs[1]}) == 1,
                    "Data delete accepts MIME and raw contact columns");
            check(provider.delete(local, null, null) == 1, "Local raw contact is removed");
            try (Cursor c = provider.query(syncRawUri, null, "_id = ?",
                    new String[] {Long.toString(localId)}, null)) {
                check(c.getCount() == 0, "A local raw contact has no sync tombstone");
            }

            // Normal delete soft-deletes a raw contact that belongs to an account.
            Uri normalRawItem = ContentUris.withAppendedId(ContactsContract.RawContacts.CONTENT_URI, rawId);
            check(provider.delete(normalRawItem, null, null) == 1, "Normal delete soft-deletes raw_contact");
            try (Cursor c = provider.query(ContactsContract.Contacts.CONTENT_URI, null, null, null, null)) {
                check(c != null && c.getCount() == 0, "Soft-deleted contact hidden from Contacts query");
            }
            try (Cursor c = provider.query(ContactsContract.RawContacts.CONTENT_URI, null, null, null, null)) {
                check(c != null && c.getCount() == 0, "Soft-deleted raw_contact hidden from normal RawContacts query");
            }
            try (Cursor c = provider.query(syncRawUri,
                    new String[] { ContactsContract.RawContacts.DELETED, ContactsContract.RawContacts.DIRTY,
                            ContactsContract.RawContacts.VERSION, ContactsContract.RawContacts.CONTACT_ID,
                            ContactsContract.RawContacts.AGGREGATION_MODE },
                    "_id = ?", new String[] { Long.toString(rawId) }, null)) {
                check(c != null && c.moveToFirst() && c.getInt(0) == 1 && c.getInt(1) == 1
                        && c.getInt(2) == 3 && c.isNull(3)
                        && c.getInt(4) == ContactsContract.RawContacts.AGGREGATION_MODE_DISABLED,
                        "SyncAdapter sees a detached, dirty tombstone with aggregation disabled");
            }
            try (Cursor c = provider.query(ContactsContract.DeletedContacts.CONTENT_URI,
                    new String[] { ContactsContract.DeletedContacts.CONTACT_ID }, null, null, null)) {
                check(c != null && c.getCount() == 2, "deleted_contacts records both removed aggregate contacts");
            }

            // Sync-adapter delete hard-deletes completely
            Uri syncRawItem = ContentUris.withAppendedId(ContactsContract.RawContacts.CONTENT_URI, rawId)
                    .buildUpon().appendQueryParameter(ContactsContract.CALLER_IS_SYNCADAPTER, "true").build();
            check(provider.delete(syncRawItem, null, null) == 1, "SyncAdapter delete hard-deletes raw_contact");
            try (Cursor c = provider.query(syncRawUri, null, "_id = ?",
                    new String[] { Long.toString(rawId) }, null)) {
                check(c != null && c.getCount() == 0, "Hard-deleted raw_contact removed completely");
            }

            Uri scopedAccount = syncRawUri.buildUpon()
                    .appendQueryParameter(ContactsContract.RawContacts.ACCOUNT_NAME, "scoped@example.org")
                    .appendQueryParameter(ContactsContract.RawContacts.ACCOUNT_TYPE, "com.example.sync")
                    .build();
            Uri otherDataSet = scopedAccount.buildUpon()
                    .appendQueryParameter(ContactsContract.RawContacts.DATA_SET, "other").build();
            Uri original = provider.insert(scopedAccount, new ContentValues());
            Uri preserved = provider.insert(otherDataSet, new ContentValues());
            Uri settings = ContactsContract.Settings.CONTENT_URI;
            Uri scopedSettings = settings.buildUpon()
                    .appendQueryParameter(ContactsContract.Settings.ACCOUNT_NAME, "scoped@example.org")
                    .appendQueryParameter(ContactsContract.Settings.ACCOUNT_TYPE, "com.example.sync")
                    .build();
            check(provider.insert(settings, new ContentValues()) == null,
                    "No explicit setting is inserted for the local account");
            ContentValues syncSetting = new ContentValues();
            syncSetting.put(ContactsContract.Settings.SHOULD_SYNC, 0);
            check(scopedSettings.equals(provider.insert(scopedSettings, syncSetting))
                    && scopedSettings.equals(provider.insert(scopedSettings, syncSetting)),
                    "Settings upsert returns a stable account URI");
            try (Cursor c = provider.query(scopedSettings,
                    new String[] {ContactsContract.Settings.ANY_UNSYNCED,
                            ContactsContract.Settings.UNGROUPED_COUNT}, null, null, null)) {
                check(c != null && c.getCount() == 1 && c.moveToFirst()
                        && c.getInt(0) == 1 && c.getInt(1) == 1,
                        "Settings upsert preserves one account row and derives its summaries");
            }
            syncSetting.put(ContactsContract.Settings.SHOULD_SYNC, 1);
            check(provider.update(scopedSettings, syncSetting, null, null) == 1,
                    "Settings update modifies the account row");
            check(provider.delete(scopedSettings, null, null) == 0,
                    "Settings cannot be removed while a raw contact references their account");
            try (Cursor c = provider.query(scopedAccount, new String[] {"_id"}, null, null, null)) {
                check(c != null && c.getCount() == 1 && c.moveToFirst()
                        && c.getLong(0) == ContentUris.parseId(original),
                        "Account parameters scope the query to the requested data set");
            }
            check(provider.delete(scopedAccount, null, null) == 1,
                    "Account-scoped delete removes only the requested data set");
            check(provider.delete(scopedSettings, null, null) == 1,
                    "Settings can be removed after the last account reference is deleted");
            try (Cursor c = provider.query(preserved, new String[] {"_id"}, null, null, null)) {
                check(c != null && c.getCount() == 1 && c.moveToFirst()
                        && c.getLong(0) == ContentUris.parseId(preserved),
                        "Account-scoped delete preserves the other data set");
            }
        } finally {
            provider.shutdown();
        }
    }

    private static ApkPackage fakeApp(Unsafe unsafe, String pkgName, int uid, int targetSdk,
            String... perms) throws Exception {
        PackageImpl parsed = (PackageImpl) PackageImpl.forTesting(pkgName, "/fixture/" + pkgName + "/base.apk");
        parsed.setEnabled(true);
        parsed.setTargetSdkVersion(targetSdk);
        for (String perm : perms) {
            parsed.addUsesPermission(new ParsedUsesPermissionImpl(perm, 0, Collections.emptySet()));
        }
        parsed.hideAsFinal();
        ApkPackage apk = (ApkPackage) unsafe.allocateInstance(ApkPackage.class);
        field(ApkPackage.class, "packageName").set(apk, pkgName);
        field(ApkPackage.class, "parsed").set(apk, parsed);
        field(ApkPackage.class, "apkPath").set(apk, "/fixture/" + pkgName + "/base.apk");
        field(ApkPackage.class, "mDataDir").set(apk, "/fixture/" + pkgName + "/data");
        field(ApkPackage.class, "mUid").set(apk, uid);
        field(ApkPackage.class, "sharedLibraries").set(apk, SharedLibraryGraph.EMPTY);
        field(ApkPackage.class, "mSigningIdentityChecked").set(apk, true);
        field(ApkPackage.class, "mVerifiedSignatures").set(apk,
                new Signature[] { new Signature(new byte[] { (byte) uid }) });
        return apk;
    }

    private static ApkPackage conflictingAuthorityPkg(Unsafe unsafe, String pkgName, int uid,
            String authority) throws Exception {
        PackageImpl parsed = (PackageImpl) PackageImpl.forTesting(pkgName, "/fixture/" + pkgName + "/base.apk");
        parsed.setEnabled(true);
        parsed.setTargetSdkVersion(36);
        ParsedProviderImpl p = new ParsedProviderImpl();
        p.setName(pkgName + ".HijackContacts");
        p.setPackageName(pkgName);
        p.setAuthority(authority);
        p.setEnabled(true);
        parsed.addProvider(p);
        parsed.hideAsFinal();
        ApkPackage apk = (ApkPackage) unsafe.allocateInstance(ApkPackage.class);
        field(ApkPackage.class, "packageName").set(apk, pkgName);
        field(ApkPackage.class, "parsed").set(apk, parsed);
        field(ApkPackage.class, "apkPath").set(apk, "/fixture/" + pkgName + "/base.apk");
        field(ApkPackage.class, "mDataDir").set(apk, "/fixture/" + pkgName + "/data");
        field(ApkPackage.class, "mUid").set(apk, uid);
        field(ApkPackage.class, "sharedLibraries").set(apk, SharedLibraryGraph.EMPTY);
        field(ApkPackage.class, "mSigningIdentityChecked").set(apk, true);
        field(ApkPackage.class, "mVerifiedSignatures").set(apk,
                new Signature[] { new Signature(new byte[] { (byte) uid }) });
        return apk;
    }

    private static void as(int pid, int uid, Operation op) throws Exception {
        long old = Binder.clearCallingIdentity();
        try {
            Binder.restoreCallingIdentity(((long) uid << 32) | (pid & 0xffffffffL));
            check(Binder.getCallingPid() == pid && Binder.getCallingUid() == uid,
                    "Native Binder identity unavailable");
            op.run();
        } finally {
            Binder.restoreCallingIdentity(old);
        }
    }

    private static AttributionSource source(int uid, String pkg) {
        return new AttributionSource.Builder(uid)
                .setPid(Binder.getCallingPid())
                .setPackageName(pkg)
                .build();
    }

    @SuppressWarnings("unchecked")
    private static void testSecurityAppOpsUriGrantsAndPackageManager(File dbDir) throws Exception {
        Field unsafeField = Unsafe.class.getDeclaredField("theUnsafe");
        unsafeField.setAccessible(true);
        Unsafe unsafe = (Unsafe) unsafeField.get(null);

        ApkPackage appNone = fakeApp(unsafe, PKG_NONE, 13301, 36);
        ApkPackage appRead = fakeApp(unsafe, PKG_READ, 13302, 36, Manifest.permission.READ_CONTACTS);
        ApkPackage appWrite = fakeApp(unsafe, PKG_WRITE, 13303, 36,
                Manifest.permission.READ_CONTACTS, Manifest.permission.WRITE_CONTACTS);
        ApkPackage appLegacy = fakeApp(unsafe, PKG_LEGACY, 13304, 22, Manifest.permission.READ_CONTACTS);
        ApkPackage hijackBoot = conflictingAuthorityPkg(unsafe, "fixture.hijack.contacts", 13305, "com.android.contacts");

        PackageManagerService pm = (PackageManagerService) construct(PackageManagerService.class,
                new Class<?>[] { Collection.class, boolean.class },
                Arrays.asList(appNone, appRead, appWrite, appLegacy, hijackBoot), false);
        check(pm.get("fixture.hijack.contacts") == null,
                "PM constructor safely skips package declaring com.android.contacts authority");

        ActivityTaskManagerService atm = (ActivityTaskManagerService) construct(
                ActivityTaskManagerService.class, new Class<?>[] { PackageManagerService.class }, pm);
        Class<?> notificationsType = Class.forName("com.gesher.server.NotificationManagerService");
        Object notifications = construct(notificationsType, new Class<?>[0]);
        ActivityManagerService am = (ActivityManagerService) construct(ActivityManagerService.class,
                new Class<?>[] { ActivityTaskManagerService.class, PackageManagerService.class, notificationsType },
                atm, pm, notifications);
        Class<?> syncType = Class.forName("com.gesher.server.SyncManager");
        Object sync = construct(syncType, new Class<?>[] { ActivityManagerService.class, PackageManagerService.class },
                am, pm);
        IContentService content = (IContentService) construct(Class.forName("com.gesher.server.ContentService"),
                new Class<?>[] { syncType }, sync);

        as(Process.myPid(), Process.SYSTEM_UID, () -> {
            pm.grantRuntimePermission(PKG_READ, Manifest.permission.READ_CONTACTS, 0);
            pm.grantRuntimePermission(PKG_WRITE, Manifest.permission.READ_CONTACTS, 0);
            pm.grantRuntimePermission(PKG_WRITE, Manifest.permission.WRITE_CONTACTS, 0);
        });

        Class<?> processType = Class.forName("com.gesher.server.ActivityTaskManagerService$ProcessRecord");
        List<Object> processes = (List<Object>) field(ActivityTaskManagerService.class, "mProcesses").get(atm);
        int[][] ids = { { 9301, 13301 }, { 9302, 13302 }, { 9303, 13303 }, { 9304, 13304 } };
        String[] pkgs = { PKG_NONE, PKG_READ, PKG_WRITE, PKG_LEGACY };
        Object[] recs = new Object[pkgs.length];
        IApplicationThread[] threads = new IApplicationThread[pkgs.length];
        for (int i = 0; i < pkgs.length; i++) {
            final int pid = ids[i][0], uid = ids[i][1];
            final String pkg = pkgs[i];
            IApplicationThread thread = new IApplicationThread.Default() {
                private final Binder binder = new Binder();
                @Override public IBinder asBinder() { return binder; }
            };
            threads[i] = thread;
            Object[] holder = new Object[1];
            as(pid, uid, () -> holder[0] = construct(processType,
                    new Class<?>[] { ActivityTaskManagerService.class, int.class, IApplicationThread.class },
                    atm, pid, thread));
            method(ActivityTaskManagerService.class, "assignPackage",
                    processType, String.class, String.class).invoke(atm, holder[0], pkg, pkg);
            field(processType, "ready").setBoolean(holder[0], true);
            processes.add(holder[0]);
            recs[i] = holder[0];
        }
        Object procNone = recs[0], procRead = recs[1], procWrite = recs[2], procLegacy = recs[3];
        IApplicationThread threadRead = threads[1];

        Object providers = field(ActivityManagerService.class, "mProviders").get(am);
        Class<?> cpType = providers.getClass();
        Method getProvider = method(cpType, "getContentProvider", processType, String.class, String.class);
        Object uriGrants = method(cpType, "uriGrants").invoke(providers);
        Method canAccess = method(uriGrants.getClass(), "canAccess", ApkPackage.class, Uri.class, int.class, int.class);
        ContentProvider contactsProv = (ContentProvider) method(cpType, "contacts").invoke(providers);

        IContentObserver observer = new IContentObserver.Stub() {
            @Override public void onChange(boolean self, Uri uri, int user) { }
            @Override public void onChangeEtc(boolean self, Uri[] uris, int flags, int user) { }
        };

        Field cacheField = ServiceManager.class.getDeclaredField("sCache");
        cacheField.setAccessible(true);
        Map<String, IBinder> cache = (Map<String, IBinder>) cacheField.get(null);
        Map<String, IBinder> previousCache = new java.util.HashMap<>(cache);
        Field smField = ServiceManager.class.getDeclaredField("sServiceManager");
        smField.setAccessible(true);
        Object previousSm = smField.get(null);

        Map<String, IBinder> testServices = new java.util.LinkedHashMap<>();
        testServices.put("package", StandIn.of(android.content.pm.IPackageManager.class, pm).asBinder());
        testServices.put(Context.DISPLAY_SERVICE,
                StandIn.of(IDisplayManager.class, new Services.DisplayManager()).asBinder());
        testServices.put("permissionmgr", StandIn.of(IPermissionManager.class, pm.permissions()).asBinder());
        testServices.put(Context.APP_OPS_SERVICE,
                StandIn.of(IAppOpsService.class, pm.appOps()).asBinder());
        IPermissionChecker permChecker = (IPermissionChecker) construct(
                Class.forName("com.gesher.server.AppOpsPermissionChecker"),
                new Class<?>[] { PackageManagerService.class }, pm);
        testServices.put(Context.PERMISSION_CHECKER_SERVICE,
                StandIn.of(IPermissionChecker.class, permChecker).asBinder());
        testServices.put(Context.ACTIVITY_SERVICE, StandIn.of(IActivityManager.class, am).asBinder());
        testServices.put(ContentResolver.CONTENT_SERVICE_NAME,
                StandIn.of(IContentService.class, content).asBinder());
        Constructor<?> smCtor = Services.ServiceManagerStandIn.class.getDeclaredConstructor(Map.class);
        smCtor.setAccessible(true);
        IServiceManager inProcessSm = (IServiceManager) smCtor.newInstance(testServices);
        smField.set(null, StandIn.of(IServiceManager.class, inProcessSm).asInterface());
        cache.putAll(testServices);
        SystemFeaturesCache.setInstance(new SystemFeaturesCache(pm.getSystemAvailableFeatures().getList()));

        try {
            testContactsSchemaViewsStrictAndFallback(dbDir);
            testOrdinaryDiscoveryRoutes(dbDir);
            testContactablesRoutes(dbDir);
            testContactablesPhonePrefixes(dbDir);
            testContactablesNamesAndUpgrade(dbDir);
            testOrdinaryThumbnails(dbDir);
            testProfileNamespaceAndLifecycle(dbDir);
            testProfileAssetsAndSyncState(dbDir);
            testProfileStatusUpdates(dbDir);
            testFreshSchemaAndPersistence(dbDir);
            testApplyBatchAndSyncAdapterSemantics(dbDir);

            // Unprivileged package denied
            as(9301, 13301, () -> {
                rejects(SecurityException.class, () -> getProvider.invoke(
                        providers, procNone, PKG_NONE, "com.android.contacts"));
                rejects(SecurityException.class, () -> content.registerContentObserver(
                        ContactsContract.Contacts.CONTENT_URI, true, observer, 0, 36));
            });

            // Write app creates two contacts via IContentProvider
            Uri[] contactUris = new Uri[2];
            as(9303, 13303, () -> {
                ContentProviderHolder h = (ContentProviderHolder) getProvider.invoke(
                        providers, procWrite, PKG_WRITE, "com.android.contacts");
                check(h != null && h.provider != null && h.info != null
                        && Manifest.permission.READ_CONTACTS.equals(h.info.readPermission)
                        && Manifest.permission.WRITE_CONTACTS.equals(h.info.writePermission)
                        && h.info.grantUriPermissions,
                        "Write app acquires contacts holder with permissions and grantUriPermissions");
                for (int i = 0; i < 2; i++) {
                    Uri rawUri = h.provider.insert(source(13303, PKG_WRITE),
                            ContactsContract.RawContacts.CONTENT_URI, new ContentValues(), null);
                    long rawId = ContentUris.parseId(rawUri);
                    ContentValues nm = new ContentValues();
                    nm.put(ContactsContract.Data.RAW_CONTACT_ID, rawId);
                    nm.put(ContactsContract.Data.MIMETYPE,
                            ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE);
                    nm.put(ContactsContract.CommonDataKinds.StructuredName.DISPLAY_NAME, "Contact " + (i + 1));
                    h.provider.insert(source(13303, PKG_WRITE), ContactsContract.Data.CONTENT_URI, nm, null);
                    ContentValues phone = new ContentValues();
                    phone.put(ContactsContract.Data.RAW_CONTACT_ID, rawId);
                    phone.put(ContactsContract.Data.MIMETYPE, ContactsContract.CommonDataKinds.Phone.CONTENT_ITEM_TYPE);
                    phone.put(ContactsContract.CommonDataKinds.Phone.NUMBER, "+1650555010" + (i + 1));
                    h.provider.insert(source(13303, PKG_WRITE), ContactsContract.Data.CONTENT_URI, phone, null);
                    try (Cursor rc = h.provider.query(source(13303, PKG_WRITE),
                            ContentUris.withAppendedId(ContactsContract.RawContacts.CONTENT_URI, rawId),
                            new String[] { ContactsContract.RawContacts.CONTACT_ID }, null, null)) {
                        check(rc != null && rc.moveToFirst(), "Lookup contact_id for raw_contact " + i);
                        contactUris[i] = ContentUris.withAppendedId(
                                ContactsContract.Contacts.CONTENT_URI, rc.getLong(0));
                    }
                }
                AttributionSource writer = source(13303, PKG_WRITE);
                Uri profileRaw = h.provider.insert(writer, ContactsContract.Profile.CONTENT_RAW_CONTACTS_URI,
                        new ContentValues(), null);
                ContentValues profileName = new ContentValues();
                profileName.put(ContactsContract.Data.RAW_CONTACT_ID, ContentUris.parseId(profileRaw));
                profileName.put(ContactsContract.Data.MIMETYPE,
                        ContactsContract.CommonDataKinds.StructuredName.CONTENT_ITEM_TYPE);
                profileName.put(ContactsContract.CommonDataKinds.StructuredName.DISPLAY_NAME, "Transport Profile");
                Uri profileData = h.provider.insert(writer, ContactsContract.Data.CONTENT_URI, profileName, null);
                check(ContactsContract.isProfileId(ContentUris.parseId(profileData)),
                        "Transport Data insert with a Profile raw routes into the Profile namespace");
            });

            // Read app queries via IContentProvider (with notification URI registration + close cleanup)
            as(9302, 13302, () -> {
                ContentProviderHolder h = (ContentProviderHolder) getProvider.invoke(
                        providers, procRead, PKG_READ, "com.android.contacts");
                try (Cursor c = h.provider.query(source(13302, PKG_READ),
                        ContactsContract.Contacts.CONTENT_URI,
                        new String[] { ContactsContract.Contacts._ID, ContactsContract.Contacts.DISPLAY_NAME },
                        null, null)) {
                    check(c != null && c.getCount() == 2,
                            "Read app queries contacts via IContentProvider cleanly");
                }
                try (Cursor c = h.provider.query(source(13302, PKG_READ),
                        ContactsContract.CommonDataKinds.Contactables.CONTENT_URI, new String[] {"data1"}, null, null)) {
                    check(c != null && c.getCount() == 2, "READ_CONTACTS admits the populated contactables route");
                }
                ArrayList<ContentProviderOperation> queries = new ArrayList<>();
                queries.add(ContentProviderOperation.newAssertQuery(ContactsContract.Contacts.CONTENT_URI)
                        .withExpectedCount(2).build());
                ContentProviderResult[] results = h.provider.applyBatch(
                        source(13302, PKG_READ), "com.android.contacts", queries);
                check(results.length == 1 && results[0].count == 2,
                        "Read-only caller applies an assert-only batch over provider transport");
                rejects(SecurityException.class, () -> h.provider.insert(
                        source(13302, PKG_READ), ContactsContract.RawContacts.CONTENT_URI, new ContentValues(), null));
                try (AssetFileDescriptor afd = h.provider.openAssetFile(source(13302, PKG_READ),
                                ContactsContract.Profile.CONTENT_VCARD_URI, "r", null);
                        InputStream stream = afd.createInputStream()) {
                    String text = new String(stream.readAllBytes(), StandardCharsets.UTF_8);
                    check(text.contains("FN:Transport Profile"),
                            "Read-authorized caller opens the actual Profile vCard over provider transport");
                }
                rejects(SecurityException.class, () -> h.provider.insert(source(13302, PKG_READ),
                        ContactsContract.Profile.CONTENT_RAW_CONTACTS_URI, new ContentValues(), null));
            });

            // Legacy targetSdk 22 app: allowed initially, denied by AppOps once FLAG_PERMISSION_REVOKED_COMPAT is set
            as(9304, 13304, () -> {
                ContentProviderHolder h = (ContentProviderHolder) getProvider.invoke(
                        providers, procLegacy, PKG_LEGACY, "com.android.contacts");
                try (Cursor c = h.provider.query(source(13304, PKG_LEGACY),
                        ContactsContract.Contacts.CONTENT_URI,
                        new String[] { ContactsContract.Contacts._ID }, null, null)) {
                    check(c != null && c.getCount() == 2, "Legacy targetSdk 22 app initially reads contacts");
                }
                for (Uri uri : List.of(ContactsContract.CommonDataKinds.Contactables.CONTENT_URI,
                        ContactsContract.CommonDataKinds.Contactables.CONTENT_FILTER_URI.buildUpon().appendPath("+1650").build())) {
                    try (Cursor c = h.provider.query(source(13304, PKG_LEGACY), uri, new String[] {"data1"}, null, null)) {
                        check(c != null && c.getCount() == 2, "legacy caller initially receives real rows from both contactables routes");
                    }
                }
            });
            as(Process.myPid(), Process.SYSTEM_UID, () -> pm.permissions().updatePermissionFlags(
                    PKG_LEGACY, Manifest.permission.READ_CONTACTS,
                    PackageManager.FLAG_PERMISSION_REVOKED_COMPAT,
                    PackageManager.FLAG_PERMISSION_REVOKED_COMPAT, true, "default:0", 0));
            check(pm.permissions().checkPermission(PKG_LEGACY, Manifest.permission.READ_CONTACTS)
                            == PackageManager.PERMISSION_GRANTED,
                    "Legacy compat revocation preserves checkPermission == GRANTED");
            as(9304, 13304, () -> {
                ContentProviderHolder h = (ContentProviderHolder) getProvider.invoke(
                        providers, procLegacy, PKG_LEGACY, "com.android.contacts");
                try (Cursor c = h.provider.query(source(13304, PKG_LEGACY),
                        ContactsContract.Contacts.CONTENT_URI,
                        new String[] {ContactsContract.Contacts._ID}, null, null)) {
                    check(c != null && c.getCount() == 0,
                            "Revoked legacy AppOp returns a rejected query with no rows");
                }
                for (Uri uri : List.of(ContactsContract.CommonDataKinds.Contactables.CONTENT_URI,
                        ContactsContract.CommonDataKinds.Contactables.CONTENT_FILTER_URI.buildUpon().appendPath("+1650").build())) {
                    try (Cursor c = h.provider.query(source(13304, PKG_LEGACY), uri, new String[] {"data1"}, null, null)) {
                        check(c != null && c.getCount() == 0, "revoked READ_CONTACTS AppOp blocks both contactables routes");
                    }
                }
            });

            // URI grant grants read access on contactUris[0] without READ_CONTACTS, denies contactUris[1]
            Uri grantedUri = contactUris[0];
            Uri ungrantedUri = contactUris[1];
            as(9302, 13302, () -> am.grantUriPermission(threadRead, PKG_NONE, grantedUri, READ_FLAG, 0));
            check((Boolean) canAccess.invoke(uriGrants, appNone, grantedUri, READ_FLAG, 0),
                    "UriGrants permits granted contact URI");
            check(!(Boolean) canAccess.invoke(uriGrants, appNone, ungrantedUri, READ_FLAG, 0),
                    "UriGrants denies ungranted contact URI");
            as(9301, 13301, () -> {
                ContentProviderHolder h = (ContentProviderHolder) getProvider.invoke(
                        providers, procNone, PKG_NONE, "com.android.contacts");
                check(h != null && h.provider != null, "URI-granted app acquires com.android.contacts holder");
                AttributionSource caller = source(13301, PKG_NONE);
                try (Cursor c = h.provider.query(caller, grantedUri,
                        new String[] {ContactsContract.Contacts.DISPLAY_NAME}, null, null)) {
                    check(c != null && c.getCount() == 1 && c.moveToFirst()
                            && "Contact 1".equals(c.getString(0)),
                            "URI-granted app reads granted contact row");
                }
                rejects(SecurityException.class, () -> h.provider.query(caller, ungrantedUri,
                        new String[] {ContactsContract.Contacts._ID}, null, null));
                rejects(SecurityException.class, () -> h.provider.query(caller,
                        ContactsContract.Contacts.CONTENT_URI,
                        new String[] {ContactsContract.Contacts._ID}, null, null));
                rejects(SecurityException.class, () -> h.provider.query(caller,
                        ContactsContract.CommonDataKinds.Contactables.CONTENT_URI, new String[] {"data1"}, null, null));
                rejects(SecurityException.class, () -> h.provider.query(caller,
                        ContactsContract.CommonDataKinds.Contactables.CONTENT_FILTER_URI.buildUpon().appendPath("+1650").build(),
                        new String[] {"data1"}, null, null));
                rejects(SecurityException.class, () -> h.provider.delete(caller, grantedUri, null));
                rejects(SecurityException.class, () -> h.provider.query(caller,
                        ContactsContract.Profile.CONTENT_URI, new String[] {"_id"}, null, null));
                rejects(SecurityException.class, () -> h.provider.openAssetFile(caller,
                        ContactsContract.Profile.CONTENT_VCARD_URI, "r", null));
                rejects(SecurityException.class, () -> h.provider.query(caller,
                        ContactsContract.StatusUpdates.PROFILE_CONTENT_URI,
                        new String[] {ContactsContract.StatusUpdates.STATUS}, null, null));
            });
        } finally {
            contactsProv.shutdown();
            cache.clear();
            cache.putAll(previousCache);
            smField.set(null, previousSm);
        }

        // PackageManager resolution & legacy authority absence
        ProviderInfo contactsInfo = pm.resolveContentProvider("com.android.contacts", 0, 0);
        check(contactsInfo != null && BUILT_IN_PKG.equals(contactsInfo.packageName)
                && Manifest.permission.READ_CONTACTS.equals(contactsInfo.readPermission)
                && Manifest.permission.WRITE_CONTACTS.equals(contactsInfo.writePermission)
                && contactsInfo.grantUriPermissions,
                "PM resolves com.android.contacts with permissions and URI grants");
        check(pm.resolveContentProvider("contacts", 0, 0) == null,
                "PM must not resolve dropped legacy contacts authority");
        check(pm.resolveContentProvider("com.android.contacts", 0, 10) == null,
                "PM resolveContentProvider denies user 10");
        check(pm.getProviderInfo(new ComponentName(BUILT_IN_PKG,
                "com.android.providers.contacts.ContactsProvider2"), 0, 0) != null,
                "PM getProviderInfo resolves ContactsProvider2");
        PackageInfo builtInPkg = pm.getPackageInfo(BUILT_IN_PKG, PackageManager.GET_PROVIDERS, 0);
        check(builtInPkg != null && builtInPkg.providers != null
                && Arrays.stream(builtInPkg.providers).anyMatch(p -> "call_log".equals(p.authority))
                && Arrays.stream(builtInPkg.providers).anyMatch(p -> "com.android.contacts".equals(p.authority)),
                "Platform package exposes both ContactsProvider2 and CallLogProvider");

        check(Arrays.equals(pm.getPackagesForUid(Process.SYSTEM_UID),
                        new String[] {BUILT_IN_PKG}), "Contacts retains the platform UID package identity");

        // Admission & prepareAdd reject claiming com.android.contacts or legacy? Only com.android.contacts is system-owned
        Class<?> support = Class.forName("com.gesher.server.ContactsProviderSupport");
        Method admit = method(support, "checkPackageAdmission", ApkPackage.class);
        ApkPackage hijack = conflictingAuthorityPkg(unsafe, "fixture.hijack.ct", 13398, "com.android.contacts");
        rejects(PackageParser.PackageParserException.class, () -> admit.invoke(null, hijack));
        Method prepareAdd = method(PackageManagerService.class, "prepareAdd", ApkPackage.class);
        rejects(IllegalArgumentException.class, () -> prepareAdd.invoke(pm, hijack));
    }

    public static void main(String[] args) throws Exception {
        if (Looper.myLooper() == null) Looper.prepareMainLooper();
        GesherSettingsContext.prepare();
        System.loadLibrary("android_runtime");
        AssetManager.createSystemAssetsInZygoteLocked(false,
                System.getenv("ANDROID_ROOT") + "/framework/framework-res.apk");
        String previousData = System.getenv("ANDROID_DATA");
        Path data = previousData == null
                ? Files.createTempDirectory("gesher-contacts-provider-contract-")
                : Files.createTempDirectory(Path.of(previousData), "gesher-contacts-provider-contract-");
        try {
            Os.setenv("ANDROID_DATA", data.toString(), true);
            testSecurityAppOpsUriGrantsAndPackageManager(data.toFile());
            System.out.println("ContactsProviderContractTest all passed: " + sChecks + " checks");
        } finally {
            if (previousData == null) Os.unsetenv("ANDROID_DATA");
            else Os.setenv("ANDROID_DATA", previousData, true);
            try (Stream<Path> walk = Files.walk(data)) {
                for (Path p : (Iterable<Path>) walk.sorted(Comparator.reverseOrder())::iterator) {
                    Files.deleteIfExists(p);
                }
            }
        }
    }
}
