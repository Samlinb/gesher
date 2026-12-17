/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package gesher.services;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.AppOpsManager;
import android.app.IActivityTaskManager;
import android.app.IApplicationThread;
import android.app.servertransaction.ActivityResultItem;
import android.app.servertransaction.ClientTransaction;
import android.app.servertransaction.ClientTransactionItem;
import android.app.servertransaction.PauseActivityItem;
import android.app.servertransaction.ResumeActivityItem;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.InstallSourceInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.content.res.AssetFileDescriptor;
import android.content.res.AssetManager;
import android.net.Uri;
import android.os.Binder;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import com.android.internal.pm.parsing.pkg.PackageImpl;
import com.android.internal.pm.pkg.component.ParsedActivityImpl;
import com.android.internal.pm.pkg.component.ParsedProviderImpl;
import com.android.internal.pm.pkg.component.ParsedUsesPermissionImpl;
import com.gesher.server.ApkPackage;
import com.gesher.server.PackageManagerService;
import java.io.File;
import java.io.FileNotFoundException;
import java.lang.reflect.*;
import java.nio.file.Files;
import java.util.*;
import java.util.concurrent.Callable;
import java.util.concurrent.Executor;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Supplier;

/**
 * ACTION_INSTALL_PACKAGE / ACTION_VIEW of an APK content URI (issue #695) through the actual
 * PackageManager, ActivityTaskManager and package installer. Fixtures: the requesting app's
 * metadata and process, its provider's bytes, the host consent answer and the Control Center.
 */
public final class PackageInstallIntentTest {
    private static final String APK = "application/vnd.android.package-archive";
    private static final String EXTRA_INSTALL_RESULT = "android.intent.extra.INSTALL_RESULT";
    private static final ComponentName INSTALL_START =
            new ComponentName("android", "com.gesher.server.InstallStart");
    private static final String REQUESTER = "fixture.installintent.requester";
    private static final String UNDECLARED = "fixture.installintent.undeclared";
    private static int checks;

    private static void require(boolean condition, String reason) {
        if (!condition) throw new AssertionError(reason);
        checks++;
    }
    private interface Action { void run() throws Exception; }
    private static void rejected(Action action, Class<? extends Throwable> expected) throws Exception {
        try { action.run(); }
        catch (Throwable e) {
            while (e instanceof InvocationTargetException) e = ((InvocationTargetException) e).getCause();
            require(expected.isInstance(e), "Wrong failure class: " + e);
            return;
        }
        throw new AssertionError("Operation should fail: " + expected.getSimpleName());
    }
    private static Field field(Class<?> type, String name) throws Exception {
        Field value = type.getDeclaredField(name);
        value.setAccessible(true);
        return value;
    }
    private static Method method(Class<?> type, String name, Class<?>... args) throws Exception {
        Method m = type.getDeclaredMethod(name, args); m.setAccessible(true); return m;
    }
    private static Object construct(Class<?> type, Class<?>[] types, Object... args) throws Exception {
        Constructor<?> c = type.getDeclaredConstructor(types); c.setAccessible(true); return c.newInstance(args);
    }

    /** A requesting app: its installed metadata with a private FileProvider, a live process and activity. */
    private static final class App {
        final String name;
        final int uid, pid;
        ApkPackage code;
        IApplicationThread thread;
        IBinder origin;
        final List<ClientTransaction> transactions = Collections.synchronizedList(new ArrayList<>());
        int pauses, resumes;

        App(String name, int uid, int pid) { this.name = name; this.uid = uid; this.pid = pid; }
        String authority() { return name + ".files"; }
        Uri file(String path) { return Uri.parse("content://" + authority() + "/apk/" + path); }

        List<ClientTransactionItem> items() {
            List<ClientTransactionItem> items = new ArrayList<>();
            synchronized (transactions) {
                for (ClientTransaction t : transactions) items.addAll(t.getTransactionItems());
            }
            return items;
        }
    }

    @SuppressWarnings("unchecked")
    private static App app(Object atm, PackageManagerService pm, String name, int uid, int pid,
            byte certificate, boolean declares, android.content.pm.Signature[] signers) throws Exception {
        App app = new App(name, uid, pid);
        String[] permissions = declares
                ? new String[]{android.Manifest.permission.REQUEST_INSTALL_PACKAGES, android.Manifest.permission.INTERNET}
                : new String[]{android.Manifest.permission.INTERNET};
        ApkPackage code = ClipboardFixture.pkg(name, uid, certificate, permissions);
        // The installer of record keeps the requester's verified signer snapshot: use real certificates.
        ClipboardFixture.set(code, "mVerifiedSignatures", signers);
        PackageImpl manifest = (PackageImpl) PackageImpl.forTesting(name, code.apkPath);
        manifest.setEnabled(true);
        manifest.setTargetSdkVersion(36);
        for (String permission : permissions) {
            manifest.addUsesPermission(new ParsedUsesPermissionImpl(permission, 0, Set.of()));
        }
        ParsedActivityImpl activity = new ParsedActivityImpl();
        activity.setPackageName(name);
        activity.setName(name + ".Requester");
        activity.setEnabled(true);
        activity.setProcessName(name);
        manifest.addActivity(activity);
        // androidx FileProvider: not exported, grants URI permissions.
        ParsedProviderImpl provider = new ParsedProviderImpl();
        provider.setName(name + ".FileProvider");
        provider.setPackageName(name);
        provider.setEnabled(true);
        provider.setExported(false);
        provider.setAuthority(app.authority());
        provider.setGrantUriPermissions(true);
        provider.setProcessName(name);
        manifest.addProvider(provider);
        ClipboardFixture.set(code, "parsed", manifest.hideAsFinal());
        method(pm.getClass(), "add", ApkPackage.class).invoke(pm, code);
        app.code = code;
        ComponentName component = new ComponentName(name, name + ".Requester");
        android.content.pm.ActivityInfo info = pm.getActivityInfo(component, 0, 0);
        require(info != null && info.enabled, "Requesting app needs an enabled activity");
        app.thread = new IApplicationThread.Default() {
            final IBinder token = new Binder();
            @Override public IBinder asBinder() { return token; }
            @Override public void scheduleTransaction(ClientTransaction transaction) { app.transactions.add(transaction); }
        };
        Class<?> atmClass = atm.getClass();
        Class<?> processType = Class.forName(atmClass.getName() + "$ProcessRecord");
        // A process record takes its UID from the attaching Binder caller.
        Object process = as(app, () -> construct(processType,
                new Class<?>[]{atmClass, int.class, IApplicationThread.class}, atm, pid, app.thread));
        ClipboardFixture.set(process, "packageName", name);
        ClipboardFixture.set(process, "processName", name);
        ClipboardFixture.set(process, "packageCode", code);
        ClipboardFixture.set(process, "ready", true);
        ((List<Object>) field(atmClass, "mProcesses").get(atm)).add(process);
        Class<?> recordType = Class.forName(atmClass.getName() + "$ActivityRecord");
        Object record = construct(recordType, new Class<?>[]{atmClass, android.content.pm.ActivityInfo.class,
                Intent.class, int.class, int.class, String.class, recordType, String.class, int.class},
                atm, info, new Intent().setComponent(component), 40 + (uid % 100), pid, name, null, null, -1);
        ClipboardFixture.set(record, "app", process);
        @SuppressWarnings("rawtypes") Class<? extends Enum> state =
                (Class<? extends Enum>) field(recordType, "state").getType();
        ClipboardFixture.set(record, "state", Enum.valueOf(state, "RESUMED"));
        ((List<Object>) field(atmClass, "mActivities").get(atm)).add(record);
        ((List<Object>) field(processType, "activities").get(process)).add(record);
        app.origin = (IBinder) field(recordType, "token").get(record);
        return app;
    }

    /** Runs as the app's Binder caller (its PID and UID), as an incoming transaction would. */
    private static <T> T as(App app, Callable<T> call) throws Exception {
        long prior = Binder.clearCallingIdentity();
        try {
            Binder.restoreCallingIdentity(((long) app.uid << 32) | app.pid);
            return call.call();
        } finally {
            Binder.restoreCallingIdentity(prior);
        }
    }

    private static int start(Object atm, App app, Intent intent, int requestCode) throws Exception {
        IActivityTaskManager api = (IActivityTaskManager) atm;
        return as(app, () -> api.startActivity(app.thread, app.name, null, intent, intent.getType(),
                app.origin, "install", requestCode, 0, null, null));
    }

    /** The app's client: completes each pause and resume the server asked for. */
    private static void pump(Object atm, App app) throws Exception {
        IActivityTaskManager api = (IActivityTaskManager) atm;
        int pauses = 0, resumes = 0;
        for (ClientTransactionItem item : app.items()) {
            if (item instanceof PauseActivityItem) pauses++;
            if (item instanceof ResumeActivityItem) resumes++;
        }
        while (app.pauses < pauses) {
            app.pauses++;
            as(app, () -> { api.getActivityClientController().activityPaused(app.origin); return null; });
        }
        while (app.resumes < resumes) {
            app.resumes++;
            as(app, () -> { api.getActivityClientController().activityResumed(app.origin, false); return null; });
        }
    }

    /** Activity results the app received for {@code requestCode}: {resultCode, data}. */
    private static List<Object[]> results(App app, int requestCode) throws Exception {
        List<Object[]> found = new ArrayList<>();
        for (ClientTransactionItem item : app.items()) {
            if (!(item instanceof ActivityResultItem)) continue;
            for (Object result : (List<?>) ClipboardFixture.get(item, "mResultInfoList")) {
                if (field(result.getClass(), "mRequestCode").getInt(result) != requestCode) continue;
                found.add(new Object[]{field(result.getClass(), "mResultCode").getInt(result),
                        field(result.getClass(), "mData").get(result)});
            }
        }
        return found;
    }

    private static Object[] awaitResult(Object atm, App app, int requestCode, List<Runnable> jobs) throws Exception {
        long deadline = System.nanoTime() + java.util.concurrent.TimeUnit.SECONDS.toNanos(10);
        while (System.nanoTime() < deadline) {
            pump(atm, app);
            List<Object[]> found = results(app, requestCode);
            if (!found.isEmpty()) {
                require(found.size() == 1, "Install request answered more than once");
                return found.get(0);
            }
            if (!jobs.isEmpty()) jobs.remove(0).run();
            else Thread.sleep(10);
        }
        throw new AssertionError("Install request never answered request " + requestCode);
    }

    private static String describe(Object[] result) {
        Intent data = (Intent) result[1];
        return "result " + result[0] + (data == null ? " without data"
                : " INSTALL_RESULT " + data.getIntExtra(EXTRA_INSTALL_RESULT, 0));
    }

    private static Intent install(Uri uri, boolean returnResult) {
        Intent intent = new Intent(Intent.ACTION_INSTALL_PACKAGE).setDataAndType(uri, APK)
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        if (returnResult) intent.putExtra(Intent.EXTRA_RETURN_RESULT, true);
        return intent;
    }

    private static Map<?, ?> sessions(Object service) throws Exception {
        Object map = field(service.getClass(), "mSessions").get(service);
        synchronized (map) { return new LinkedHashMap<>((Map<?, ?>) map); }
    }

    private static void sourceMode(PackageManagerService pm, ApkPackage source, int mode) {
        require(pm.appOps().setModeIfCurrent(AppOpsManager.OP_REQUEST_INSTALL_PACKAGES, source, mode),
                "Install-source app-op was not recorded");
    }

    private static void resolution(PackageManagerService pm) throws Exception {
        Uri content = Uri.parse("content://fixture.installintent.requester.files/apk/app.apk");
        Uri file = Uri.parse("file:///sdcard/Download/app.apk");
        long flags = PackageManager.MATCH_DEFAULT_ONLY;
        for (Intent request : new Intent[]{
                new Intent(Intent.ACTION_INSTALL_PACKAGE).setDataAndType(content, APK),
                new Intent(Intent.ACTION_INSTALL_PACKAGE).setData(content),
                new Intent(Intent.ACTION_VIEW).setDataAndType(content, APK)}) {
            ResolveInfo resolved = pm.resolveIntent(request, request.getType(), flags, 0);
            require(resolved != null && INSTALL_START.equals(new ComponentName(
                    resolved.activityInfo.packageName, resolved.activityInfo.name)) && resolved.isDefault,
                    "Install request did not resolve to the package installer: " + request);
            @SuppressWarnings("unchecked") List<ResolveInfo> all =
                    pm.queryIntentActivities(request, request.getType(), flags, 0).getList();
            require(all.size() == 1, "Install request listed another or a duplicate handler: " + all);
        }
        for (Intent request : new Intent[]{
                new Intent(Intent.ACTION_INSTALL_PACKAGE).setDataAndType(file, APK),
                new Intent(Intent.ACTION_VIEW).setDataAndType(file, APK),
                new Intent(Intent.ACTION_INSTALL_PACKAGE).setData(file),
                new Intent(Intent.ACTION_INSTALL_PACKAGE).setData(Uri.parse("package:fixture.other")),
                new Intent(Intent.ACTION_VIEW).setData(content),
                new Intent(Intent.ACTION_VIEW).setDataAndType(content, "image/png"),
                new Intent(Intent.ACTION_INSTALL_PACKAGE).setDataAndType(content, APK).setPackage("fixture.other"),
                new Intent(Intent.ACTION_INSTALL_PACKAGE).setDataAndType(content, APK)
                        .addCategory(Intent.CATEGORY_BROWSABLE)}) {
            require(pm.resolveIntent(request, request.getType(), flags, 0) == null,
                    "A non-content or foreign install request resolved: " + request);
        }
        require(pm.getActivityInfo(INSTALL_START, 0, 0) != null, "Installer activity has no ActivityInfo");
        require(pm.resolveIntent(new Intent(Intent.ACTION_INSTALL_PACKAGE).setDataAndType(content, APK)
                .setComponent(INSTALL_START), APK, flags, 0) != null, "Explicit installer request not resolved");
    }

    private interface ShareRead { void run(Object share, Method open) throws Exception; }

    /** Keep provider-row tests inside real lifetime admission and cancellation control. */
    private static void withShareReader(Object atm, Object am, PackageManagerService pm,
            App requester, ShareRead action) throws Exception {
        Class<?> workApi = Class.forName("com.gesher.server.WindowsShareWork$Work");
        Class<?> controlType = Class.forName("com.gesher.server.WindowsShareWork$Control");
        Object admission = field(atm.getClass(), "mShareWork").get(atm);
        Object work = Proxy.newProxyInstance(workApi.getClassLoader(), new Class<?>[]{workApi}, (p, m, args) -> {
            Object share = method(am.getClass(), "shareStreams", android.content.pm.ApplicationInfo.class,
                    Class.forName(atm.getClass().getName() + "$ProcessRecord"), controlType).invoke(am,
                            pm.get(requester.name).applicationInfo(0), null, args[0]);
            action.run(share, method(share.getClass(), "open", Uri.class));
            ((java.util.function.BooleanSupplier)args[1]).getAsBoolean();
            return null;
        });
        method(admission.getClass(), "execute", java.util.function.BooleanSupplier.class, workApi)
                .invoke(admission, (java.util.function.BooleanSupplier)() -> true, work);
    }

    /**
     * The actual read paths (UriGrants.installRead, ActivityManagerService.openInstallContent):
     * the server-hosted Downloads provider is called with the requester's identity, so another
     * app's my_downloads row is refused without being read; a granted URI of another app's
     * provider is read; media without a grant is refused at startActivity.
     */
    private static void realReads(Object atm, Object am, PackageManagerService pm, Object service,
            App requester, App victim, File apk, Map<Uri, File> provided, List<Uri> opened,
            List<String> prompts, AtomicReference<Boolean> allow, List<Runnable> jobs, String pkg)
            throws Exception {
        // Again: services started meanwhile register their own stand-ins in the cache.
        installServiceManager(pm, am);
        Class<?> downloadsClass = Class.forName("com.gesher.server.DownloadProvider");
        Method create = method(downloadsClass, "create", am.getClass(),
                pm.getClass(), Class.forName("com.gesher.server.ConnectivityService"), File.class);
        File state = Files.createTempDirectory("gesher-install-downloads-").toFile();
        Object downloads = create.invoke(null, am, pm, null, state);
        File files = (File) field(downloadsClass, "mFilesDir").get(downloads);
        Object requests = field(downloadsClass, "mRequests").get(downloads);
        android.database.sqlite.SQLiteDatabase db = (android.database.sqlite.SQLiteDatabase)
                method(requests.getClass(), "database").invoke(requests);
        long victimRow = download(db, files, apk, victim.uid, "victim.apk");
        long ownRow = download(db, files, apk, requester.uid, "own.apk");
        Uri foreign = Uri.parse("content://downloads/my_downloads/" + victimRow);
        Uri own = Uri.parse("content://downloads/my_downloads/" + ownRow);
        // No URI grant: the requester passes the provider's INTERNET path permission as itself
        // (the attribution chain the provider heads with its own data source), so only the
        // provider's per-caller row filter can refuse the foreign row.
        Object grants = method(am.getClass(), "uriGrants").invoke(am);
        Method providerGrant = method(grants.getClass(), "grantFromProvider",
                Class.forName("com.gesher.server.ContentProviders$RegisteredProvider"), String.class,
                Uri.class, int.class);
        Object registration = field(downloadsClass, "registration").get(downloads);

        // Windows Share must enforce the same provider row boundary, including metadata.
        // The metadata-only delegability check accepts INTERNET on /my_downloads; only
        // opening as the creator prevents a different app's row from being exported.
        method(grants.getClass(), "checkGrantUriPermission_ignoreNonSystem", int.class, String.class,
                Uri.class, int.class, int.class).invoke(grants, requester.uid, null, foreign,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION, 0);
        withShareReader(atm, am, pm, requester, (share, shareOpen) -> {
            rejected(() -> shareOpen.invoke(share, foreign), FileNotFoundException.class);
            require(method(share.getClass(), "displayName", Uri.class).invoke(share, foreign) == null,
                    "Windows Share exposed another app's download metadata");
            try (java.io.InputStream input = (java.io.InputStream) shareOpen.invoke(share, own)) {
                require(Arrays.equals(input.readAllBytes(), Files.readAllBytes(apk.toPath())),
                        "Windows Share could not read the creator's own download unchanged");
            }
        });

        // Another app's private download: the provider sees the requester, filters the row
        // out, and nothing reaches consent (as system it would have read it: ACCESS_ALL).
        allow.set(true);
        prompts.clear();
        int before = opened.size();
        Object code = pm.get(pkg);
        require(start(atm, requester, install(foreign, true), 41) == ActivityManager.START_SUCCESS,
                "Foreign download install request did not start");
        Object[] refused = awaitResult(atm, requester, 41, jobs);
        require((int) refused[0] == Activity.RESULT_FIRST_USER && prompts.isEmpty()
                && opened.size() == before && pm.get(pkg) == code && sessions(service).isEmpty(),
                "Another app's download was read for the requester: " + describe(refused) + " " + prompts);

        // The requester's own download installs through the same real provider path.
        require(start(atm, requester, install(own, true), 42) == ActivityManager.START_SUCCESS,
                "Own download install request did not start");
        Object[] installed = awaitResult(atm, requester, 42, jobs);
        require((int) installed[0] == Activity.RESULT_OK && opened.size() == before
                && prompts.equals(List.of(requester.name + " " + pkg)),
                "The requester's own download did not install: " + describe(installed) + " " + prompts);

        // DownloadManager.getUriForDownloadedFile: all_downloads/<id>, readable by its owner
        // through the grant DownloadProvider.insert gives it (ACCESS_ALL_DOWNLOADS otherwise).
        Uri ownAll = Uri.parse("content://downloads/all_downloads/" + ownRow);
        Uri foreignAll = Uri.parse("content://downloads/all_downloads/" + victimRow);
        providerGrant.invoke(grants, registration, requester.name, ownAll, Intent.FLAG_GRANT_READ_URI_PERMISSION);
        providerGrant.invoke(grants, registration, victim.name, foreignAll, Intent.FLAG_GRANT_READ_URI_PERMISSION);
        withShareReader(atm, am, pm, requester, (share, shareOpen) -> {
            rejected(() -> shareOpen.invoke(share, foreignAll), SecurityException.class);
            try (java.io.InputStream input = (java.io.InputStream) shareOpen.invoke(share, ownAll)) {
                require(Arrays.equals(input.readAllBytes(), Files.readAllBytes(apk.toPath())),
                        "Windows Share could not read the creator's explicitly granted download unchanged");
            }
        });
        rejected(() -> start(atm, requester, install(foreignAll, true), 40), SecurityException.class);
        prompts.clear();
        Intent view = new Intent(Intent.ACTION_VIEW).setDataAndType(ownAll, APK)
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION).putExtra(Intent.EXTRA_RETURN_RESULT, true);
        require(start(atm, requester, view, 39) == ActivityManager.START_SUCCESS,
                "getUriForDownloadedFile install request did not start");
        Object[] updated = awaitResult(atm, requester, 39, jobs);
        require((int) updated[0] == Activity.RESULT_OK && opened.size() == before
                && prompts.equals(List.of(requester.name + " " + pkg)),
                "The requester's own all_downloads URI did not install: " + describe(updated) + " " + prompts);

        // No media provider grant: refused before anything is read.
        rejected(() -> start(atm, requester, install(Uri.parse("content://media/external/downloads/7"), true), 43),
                SecurityException.class);
        rejected(() -> start(atm, requester, install(Uri.parse("content://settings/system/x"), true), 43),
                SecurityException.class);

        // Another app's provider: readable only with a grant, exact or prefix.
        Method newOwner = method(grants.getClass(), "newOwner");
        Method grant = method(grants.getClass(), "grantFromOwner", IBinder.class, int.class,
                String.class, Uri.class, int.class, int.class, int.class);
        Uri granted = victim.file("granted.apk");
        Uri prefixed = Uri.parse("content://" + victim.authority() + "/shared/");
        Uri underPrefix = Uri.parse("content://" + victim.authority() + "/shared/nested.apk");
        provided.put(granted, apk);
        provided.put(underPrefix, apk);
        rejected(() -> start(atm, requester, install(granted, true), 44), SecurityException.class);
        grant.invoke(grants, newOwner.invoke(grants), victim.uid, requester.name, granted,
                Intent.FLAG_GRANT_READ_URI_PERMISSION, 0, 0);
        grant.invoke(grants, newOwner.invoke(grants), victim.uid, requester.name, prefixed,
                Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_PREFIX_URI_PERMISSION, 0, 0);
        allow.set(false);
        int code45 = 45;
        for (Uri uri : new Uri[]{granted, underPrefix}) {
            prompts.clear();
            int reads = opened.size();
            require(start(atm, requester, install(uri, true), code45) == ActivityManager.START_SUCCESS,
                    "Granted install request did not start: " + uri);
            Object[] declined = awaitResult(atm, requester, code45, jobs);
            require((int) declined[0] == Activity.RESULT_CANCELED && opened.size() == reads + 1
                    && opened.get(reads).equals(uri) && prompts.size() == 1,
                    "A granted URI was not read for the requester: " + uri + " " + describe(declined));
            code45++;
        }
    }

    /** The framework context the Downloads provider attaches needs these in-process services. */
    @SuppressWarnings("unchecked")
    private static void installServiceManager(PackageManagerService pm, Object am) throws Exception {
        Field cacheField = android.os.ServiceManager.class.getDeclaredField("sCache");
        cacheField.setAccessible(true);
        Map<String, IBinder> cache = (Map<String, IBinder>) cacheField.get(null);
        Field smField = android.os.ServiceManager.class.getDeclaredField("sServiceManager");
        smField.setAccessible(true);
        Map<String, IBinder> services = new LinkedHashMap<>();
        services.put("package", com.gesher.server.StandIn.of(android.content.pm.IPackageManager.class, pm).asBinder());
        services.put(android.content.Context.DISPLAY_SERVICE, com.gesher.server.StandIn.of(
                android.hardware.display.IDisplayManager.class, new com.gesher.server.Services.DisplayManager()).asBinder());
        services.put("permissionmgr", com.gesher.server.StandIn.of(
                android.permission.IPermissionManager.class, pm.permissions()).asBinder());
        services.put(android.content.Context.APP_OPS_SERVICE, com.gesher.server.StandIn.of(
                com.android.internal.app.IAppOpsService.class, pm.appOps()).asBinder());
        android.permission.IPermissionChecker checker = (android.permission.IPermissionChecker) construct(
                Class.forName("com.gesher.server.AppOpsPermissionChecker"),
                new Class<?>[]{PackageManagerService.class}, pm);
        services.put(android.content.Context.PERMISSION_CHECKER_SERVICE, com.gesher.server.StandIn.of(
                android.permission.IPermissionChecker.class, checker).asBinder());
        services.put(android.content.Context.ACTIVITY_SERVICE, com.gesher.server.StandIn.of(
                android.app.IActivityManager.class, (android.app.IActivityManager) am).asBinder());
        Constructor<?> standIn = com.gesher.server.Services.ServiceManagerStandIn.class.getDeclaredConstructor(Map.class);
        standIn.setAccessible(true);
        android.os.IServiceManager manager = (android.os.IServiceManager) standIn.newInstance(services);
        smField.set(null, com.gesher.server.StandIn.of(android.os.IServiceManager.class, manager).asInterface());
        cache.putAll(services);
        try {
            android.content.pm.SystemFeaturesCache.setInstance(
                    new android.content.pm.SystemFeaturesCache(pm.getSystemAvailableFeatures().getList()));
        } catch (IllegalStateException alreadyInitialized) {
            // Set once per process.
        }
    }

    /**
     * Another app's exported activity filtering VIEW and INSTALL_PACKAGE of APK content, with a
     * high priority Android clamps to 0 for third-party apps: InstallStart is still chosen,
     * and every later request in this test reaches the installer, not this activity.
     */
    private static void competingHandler(PackageManagerService pm) throws Exception {
        String name = "fixture.installintent.competitor";
        ApkPackage code = ClipboardFixture.pkg(name, 12998, (byte) 43);
        PackageImpl manifest = (PackageImpl) PackageImpl.forTesting(name, code.apkPath);
        manifest.setEnabled(true);
        manifest.setTargetSdkVersion(36);
        ParsedActivityImpl activity = new ParsedActivityImpl();
        activity.setPackageName(name);
        activity.setName(name + ".Installer");
        activity.setEnabled(true);
        activity.setExported(true);
        activity.setProcessName(name);
        com.android.internal.pm.pkg.component.ParsedIntentInfoImpl filter =
                new com.android.internal.pm.pkg.component.ParsedIntentInfoImpl();
        filter.setHasDefault(true);
        filter.getIntentFilter().addAction(Intent.ACTION_VIEW);
        filter.getIntentFilter().addAction(Intent.ACTION_INSTALL_PACKAGE);
        filter.getIntentFilter().addCategory(Intent.CATEGORY_DEFAULT);
        filter.getIntentFilter().addDataScheme("content");
        filter.getIntentFilter().addDataType(APK);
        filter.getIntentFilter().setPriority(999);
        activity.addIntent(filter);
        manifest.addActivity(activity);
        ClipboardFixture.set(code, "parsed", manifest.hideAsFinal());
        method(pm.getClass(), "add", ApkPackage.class).invoke(pm, code);
        Uri content = Uri.parse("content://fixture.installintent.requester.files/apk/app.apk");
        for (String action : new String[]{Intent.ACTION_VIEW, Intent.ACTION_INSTALL_PACKAGE}) {
            Intent request = new Intent(action).setDataAndType(content, APK);
            ResolveInfo chosen = pm.resolveIntent(request, APK, PackageManager.MATCH_DEFAULT_ONLY, 0);
            @SuppressWarnings("unchecked") List<ResolveInfo> all =
                    pm.queryIntentActivities(request, APK, PackageManager.MATCH_DEFAULT_ONLY, 0).getList();
            require(chosen != null && INSTALL_START.equals(new ComponentName(
                    chosen.activityInfo.packageName, chosen.activityInfo.name)),
                    "A third-party APK handler intercepted the install request: " + action);
            require(all.size() == 2 && name.equals(all.get(1).activityInfo.packageName),
                    "The installed APK handler is not listed after InstallStart: " + all);
        }
    }

    private static long download(android.database.sqlite.SQLiteDatabase db, File files, File apk,
            int uid, String name) throws Exception {
        File copy = new File(files, name);
        Files.copy(apk.toPath(), copy.toPath(), java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        android.content.ContentValues row = new android.content.ContentValues();
        row.put("uri", "http://fixture.invalid/" + name);
        row.put("_data", copy.getCanonicalPath());
        row.put("status", 200);
        row.put("destination", 1); // DESTINATION_CACHE_PARTITION
        row.put("uid", uid);
        row.put("mimetype", APK);
        row.put("total_bytes", copy.length());
        row.put("current_bytes", copy.length());
        long id = db.insert("downloads", null, row);
        require(id > 0, "Download fixture row was not stored");
        return id;
    }

    public static void main(String[] args) throws Exception {
        // The server-hosted Downloads provider attaches the framework settings context.
        if (android.os.Looper.myLooper() == null) android.os.Looper.prepareMainLooper();
        android.app.GesherSettingsContext.prepare();
        System.loadLibrary("android_runtime");
        AssetManager.createSystemAssetsInZygoteLocked(false, System.getenv("ANDROID_ROOT") + "/framework/framework-res.apk");
        File data = Files.createTempDirectory("gesher-install-intents-").toFile();
        android.system.Os.setenv("ANDROID_DATA", data.getPath(), true);
        android.system.Os.setenv("GESHER_MICROG_SPOOF", "1", true);
        File fixtures = new File(args[0]);
        File apk = new File(fixtures, "v2only.apk"), unsigned = new File(fixtures, "unsigned.apk");
        File garbage = new File(data, "garbage.apk");
        Files.write(garbage.toPath(), new byte[]{'P', 'K', 3, 4, 0, 1, 2, 3});

        Class<?> apkClass = Class.forName("com.gesher.server.ApkPackage");
        Class<?> pmClass = Class.forName("com.gesher.server.PackageManagerService");
        Class<?> atmClass = Class.forName("com.gesher.server.ActivityTaskManagerService");
        Class<?> installerClass = Class.forName("com.gesher.server.Installer");
        Class<?> serviceClass = Class.forName("com.gesher.server.PackageInstallerService");
        Class<?> consentClass = Class.forName(serviceClass.getName() + "$Consent");
        Class<?> transportClass = Class.forName("com.gesher.server.InstallFileBridge$Transport");
        Class<?> contentClass = Class.forName(serviceClass.getName() + "$InstallContent");
        Object parsed = apkClass.getMethod("parse", String.class).invoke(null, apk.getPath());
        apkClass.getMethod("prepareDataDirectories").invoke(parsed);
        String pkg = (String) apkClass.getField("packageName").get(parsed);
        PackageManagerService pm = (PackageManagerService) pmClass.getConstructor(Collection.class)
                .newInstance(Collections.singletonList(parsed));
        Object atm = construct(atmClass, new Class<?>[]{pmClass}, pm);
        Class<?> notifications = Class.forName("com.gesher.server.NotificationManagerService");
        Class<?> amClass = Class.forName("com.gesher.server.ActivityManagerService");
        Object am = construct(amClass, new Class<?>[]{atmClass, pmClass, notifications}, atm, pm,
                construct(notifications, new Class<?>[0]));
        Object backend = construct(installerClass, new Class<?>[]{pmClass, atmClass, Map.class},
                pm, atm, new LinkedHashMap<>());
        // Before any framework client caches its service: the framework context of the
        // server-hosted Downloads provider checks the caller's permissions through these.
        installServiceManager(pm, am);
        method(pm.permissions().getClass(), "attach", com.gesher.server.CallerIdentity.class)
                .invoke(pm.permissions(), new com.gesher.server.CallerIdentity(pm,
                        (com.gesher.server.ActivityTaskManagerService) atm));

        AtomicReference<String> caller = new AtomicReference<>("android");
        AtomicReference<Boolean> allow = new AtomicReference<>(false);
        List<String> prompts = Collections.synchronizedList(new ArrayList<>());
        List<Runnable> jobs = Collections.synchronizedList(new ArrayList<>());
        Object consent = Proxy.newProxyInstance(consentClass.getClassLoader(), new Class<?>[]{consentClass},
                (proxy, called, values) -> {
                    prompts.add(values[0] + " " + values[1]);
                    return allow.get();
                });
        Object transport = Proxy.newProxyInstance(transportClass.getClassLoader(), new Class<?>[]{transportClass},
                (proxy, called, values) -> {
                    if (called.getName().equals("create")) return ParcelFileDescriptor.createSocketPair();
                    ((ParcelFileDescriptor) values[0]).close(); return null;
                });
        Object service = construct(serviceClass,
                new Class<?>[]{pmClass, Executor.class, consentClass, Supplier.class, transportClass}, pm,
                (Executor) jobs::add, consent, (Supplier<String>) caller::get, transport);
        method(serviceClass, "attach", atmClass, installerClass).invoke(service, atm, backend);
        Field shell = field(serviceClass, "mShell");
        Class<?> shellType = Class.forName(serviceClass.getName() + "$DesktopShell");
        shell.set(service, Proxy.newProxyInstance(shellType.getClassLoader(), new Class<?>[]{shellType},
                (proxy, called, values) -> called.getName().equals("installed") ? null : (Runnable) () -> { }));
        // The requesting app's FileProvider: which bytes each content URI opens.
        Map<Uri, File> provided = Collections.synchronizedMap(new HashMap<>());
        List<Uri> opened = Collections.synchronizedList(new ArrayList<>());
        field(serviceClass, "mInstallContent").set(service, Proxy.newProxyInstance(contentClass.getClassLoader(),
                new Class<?>[]{contentClass}, (proxy, called, values) -> {
                    Uri uri = (Uri) values[0];
                    opened.add(uri);
                    File source = provided.get(uri);
                    if (source == null) throw new FileNotFoundException("fixture provider has no " + uri);
                    return new AssetFileDescriptor(ParcelFileDescriptor.open(source,
                            ParcelFileDescriptor.MODE_READ_ONLY), 0, AssetFileDescriptor.UNKNOWN_LENGTH);
                }));
        field(pmClass, "mInstallerService").set(pm, service);
        Field opener = Class.forName("com.gesher.server.ControlCenter").getDeclaredField("sOpenForResult");
        opener.setAccessible(true);
        List<String> visits = Collections.synchronizedList(new ArrayList<>());
        opener.set(null, Proxy.newProxyInstance(opener.getType().getClassLoader(),
                new Class<?>[]{opener.getType()}, (proxy, called, values) -> visits.add((String) values[1])));

        resolution(pm);

        android.content.pm.Signature[] signers = ApkPackage.verifySignatures(
                new File(fixtures, "rotated.apk").getPath());
        App requester = app(atm, pm, REQUESTER, 12996, 916101, (byte) 41, true, signers);
        App undeclared = app(atm, pm, UNDECLARED, 12997, 916102, (byte) 42, false, signers);
        competingHandler(pm);
        Uri good = requester.file("good.apk");
        provided.put(good, apk);
        provided.put(requester.file("unsigned.apk"), unsigned);
        provided.put(requester.file("garbage.apk"), garbage);
        provided.put(undeclared.file("good.apk"), apk);

        // A caller that does not declare REQUEST_INSTALL_PACKAGES (target SDK >= 26) is
        // refused as Android's InstallStart refuses it: RESULT_CANCELED, nothing staged.
        require(start(atm, undeclared, install(undeclared.file("good.apk"), true), 11)
                == ActivityManager.START_SUCCESS, "Undeclared install request did not start");
        Object[] refused = awaitResult(atm, undeclared, 11, jobs);
        require((int) refused[0] == Activity.RESULT_CANCELED && refused[1] == null && opened.isEmpty()
                && sessions(service).isEmpty() && prompts.isEmpty(),
                "An undeclared install source was staged or answered other than RESULT_CANCELED");

        // The server could open any provider: the caller itself must be able to read the URI.
        rejected(() -> start(atm, requester, install(undeclared.file("good.apk"), true), 12), SecurityException.class);
        rejected(() -> start(atm, requester, install(Uri.parse("content://fixture.unknown.authority/a.apk"), true), 12),
                SecurityException.class);
        require(results(requester, 12).isEmpty() && opened.isEmpty() && sessions(service).isEmpty(),
                "A foreign URI was read or answered for the requester");

        // Allowed install source, user confirms, EXTRA_RETURN_RESULT: RESULT_OK and INSTALL_SUCCEEDED,
        // with the requester recorded as initiator and installer of record.
        sourceMode(pm, requester.code, AppOpsManager.MODE_ALLOWED);
        allow.set(true);
        require(start(atm, requester, install(good, true), 21) == ActivityManager.START_SUCCESS,
                "Install request did not start");
        Object[] installed = awaitResult(atm, requester, 21, jobs);
        Intent installedData = (Intent) installed[1];
        require((int) installed[0] == Activity.RESULT_OK && installedData != null
                && installedData.getIntExtra(EXTRA_INSTALL_RESULT, 0) == PackageManager.INSTALL_SUCCEEDED,
                "Confirmed install request was not answered RESULT_OK/INSTALL_SUCCEEDED: " + describe(installed)
                        + " prompts " + prompts);
        require(prompts.equals(List.of(REQUESTER + " " + pkg)), "Consent did not name the requester: " + prompts);
        InstallSourceInfo source = pm.getInstallSourceInfo(pkg, 0);
        require(REQUESTER.equals(source.getInstallingPackageName())
                && REQUESTER.equals(source.getInitiatingPackageName()),
                "The requester is not the install's initiator and installer of record");
        require(sessions(service).isEmpty(), "Completed install request left its session");

        // Without EXTRA_RETURN_RESULT the requester gets RESULT_CANCELED, also after a real install.
        prompts.clear();
        require(start(atm, requester, install(good, false), 22) == ActivityManager.START_SUCCESS,
                "Install request without a result did not start");
        Object[] silent = awaitResult(atm, requester, 22, jobs);
        require((int) silent[0] == Activity.RESULT_CANCELED && silent[1] == null && prompts.size() == 1,
                "Install without EXTRA_RETURN_RESULT answered other than RESULT_CANCELED");

        // The user declines: RESULT_CANCELED and the installed code is unchanged.
        allow.set(false);
        prompts.clear();
        Object before = pm.get(pkg);
        require(start(atm, requester, install(good, true), 23) == ActivityManager.START_SUCCESS,
                "Declined install request did not start");
        Object[] declined = awaitResult(atm, requester, 23, jobs);
        require((int) declined[0] == Activity.RESULT_CANCELED && declined[1] == null
                && prompts.size() == 1 && pm.get(pkg) == before,
                "A declined install was not canceled or changed the package");

        // Unknown sources not yet allowed: the Control Center opens for the requester, and the
        // install continues once the user allows it there.
        sourceMode(pm, requester.code, AppOpsManager.MODE_ERRORED);
        allow.set(true);
        prompts.clear();
        int visitsBefore = visits.size();
        require(start(atm, requester, install(good, true), 24) == ActivityManager.START_SUCCESS,
                "Install request from an unapproved source did not start");
        long deadline = System.nanoTime() + java.util.concurrent.TimeUnit.SECONDS.toNanos(10);
        while (visits.size() == visitsBefore && System.nanoTime() < deadline) {
            if (!jobs.isEmpty()) jobs.remove(0).run(); else Thread.sleep(10);
        }
        require(visits.size() == visitsBefore + 1 && prompts.isEmpty() && results(requester, 24).isEmpty(),
                "Unknown-source settings did not open before consent");
        pump(atm, requester);
        // The system's staging session is not the app's: hidden from it and not usable by it.
        caller.set(REQUESTER);
        require(((android.content.pm.IPackageInstaller) service).getMySessions(REQUESTER, 0).getList().isEmpty()
                && ((android.content.pm.IPackageInstaller) service).getAllSessions(0).getList().isEmpty(),
                "The installer's staging session was listed to the requester");
        Integer staged = (Integer) sessions(service).keySet().iterator().next();
        rejected(() -> ((android.content.pm.IPackageInstaller) service).openSession(staged), SecurityException.class);
        caller.set("android");
        int pid = android.os.Process.myPid();
        long birth = com.gesher.server.Zygote.startTime(pid);
        String[] tokens = {visits.get(visitsBefore)};
        require(atmClass.getMethod("settingsScreensShown", int.class, long.class, String[].class)
                .invoke(atm, pid, birth, tokens).equals(1), "Install-source visit did not bind to the host");
        sourceMode(pm, requester.code, AppOpsManager.MODE_ALLOWED);
        require(atmClass.getMethod("settingsScreensClosed", int.class, long.class, String[].class)
                .invoke(atm, pid, birth, tokens).equals(1), "Install-source visit close was not accepted");
        Object[] approved = awaitResult(atm, requester, 24, jobs);
        require((int) approved[0] == Activity.RESULT_OK && prompts.size() == 1
                && ((Intent) approved[1]).getIntExtra(EXTRA_INSTALL_RESULT, 0) == PackageManager.INSTALL_SUCCEEDED,
                "Install did not continue after the source was allowed");

        // Invalid content never reports success: unsigned, malformed and unreadable APKs.
        int code = 31;
        for (Uri invalid : new Uri[]{requester.file("unsigned.apk"), requester.file("garbage.apk"),
                requester.file("missing.apk")}) {
            prompts.clear();
            before = pm.get(pkg);
            require(start(atm, requester, install(invalid, true), code) == ActivityManager.START_SUCCESS,
                    "Invalid install request did not start");
            Object[] failed = awaitResult(atm, requester, code, jobs);
            require((int) failed[0] == Activity.RESULT_FIRST_USER && failed[1] != null
                    && ((Intent) failed[1]).getIntExtra(EXTRA_INSTALL_RESULT, 0) == PackageManager.INSTALL_FAILED_INVALID_APK
                    && prompts.isEmpty() && pm.get(pkg) == before,
                    "Invalid APK was not answered RESULT_FIRST_USER/INSTALL_FAILED_INVALID_APK: " + invalid);
            code++;
        }
        require(sessions(service).isEmpty(), "A failed install request left its session");

        realReads(atm, am, pm, service, requester, undeclared, apk, provided, opened, prompts, allow, jobs, pkg);

        // A PendingIntent installs as its verified creator, whoever sends it.
        prompts.clear();
        allow.set(false);
        Method delegated = method(atmClass, "startActivityForVerifiedCreator", String.class,
                Intent.class, String.class, java.util.function.BooleanSupplier.class);
        require(delegated.invoke(atm, REQUESTER, install(good, true), APK,
                (java.util.function.BooleanSupplier) () -> true).equals(ActivityManager.START_SUCCESS),
                "PendingIntent install request did not start");
        deadline = System.nanoTime() + java.util.concurrent.TimeUnit.SECONDS.toNanos(10);
        while ((prompts.isEmpty() || !sessions(service).isEmpty()) && System.nanoTime() < deadline) {
            if (!jobs.isEmpty()) jobs.remove(0).run(); else Thread.sleep(10);
        }
        require(prompts.equals(List.of(REQUESTER + " " + pkg)) && sessions(service).isEmpty(),
                "PendingIntent install was not the creator's: " + prompts);
        rejected(() -> delegated.invoke(atm, REQUESTER, install(good, true), APK,
                (java.util.function.BooleanSupplier) () -> false), SecurityException.class);
        System.out.println("PackageInstallIntentTest all passed: " + checks + " checks");
    }
}
