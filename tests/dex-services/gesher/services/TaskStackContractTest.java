/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.app.ActivityManager;
import android.app.ActivityOptions;
import android.app.ActivityThread;
import android.app.IActivityManager;
import android.app.IAppTask;
import android.app.PendingIntent;
import android.app.TaskStackListener;
import android.app.TaskStackBuilder;
import android.app.TaskWindowingLayerRequestHandler;
import android.app.IActivityTaskManager;
import android.app.IApplicationThread;
import android.app.servertransaction.ClientTransaction;
import android.app.servertransaction.ActivityTransactionItem;
import android.app.servertransaction.ActivityResultItem;
import android.app.servertransaction.LaunchActivityItem;
import android.app.servertransaction.NewIntentItem;
import android.app.servertransaction.PauseActivityItem;
import android.app.servertransaction.ResumeActivityItem;
import android.app.servertransaction.StopActivityItem;
import android.app.usage.IUsageStatsManager;
import android.app.usage.UsageEvents;
import android.content.ComponentName;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.ContentResolver;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.ActivityInfo;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.IInterface;
import android.os.IRemoteCallback;
import android.os.Parcel;
import android.os.RemoteException;
import android.view.Display;
import com.android.internal.pm.parsing.pkg.PackageImpl;
import com.android.internal.pm.pkg.component.ParsedActivityImpl;
import com.gesher.server.ApkPackage;
import com.gesher.server.PackageManagerService;
import com.gesher.server.PermissionPolicy;
import com.gesher.server.StandIn;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Collection;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.function.LongSupplier;
import sun.misc.Unsafe;

/**
 * Exercises production startActivities, task snapshots and lifecycle handoffs.
 * No Android ActivityThread is simulated: test callbacks explicitly acknowledge
 * the real service's queued transitions in controlled order.
 */
public final class TaskStackContractTest {
    private static final String PKG = "fixture.taskstack";
    private static final int PID = 884370, UID = 12730;
    private static int checks;
    private static boolean realBinder = true;
    private static final Unsafe UNSAFE;
    static {
        try {
            Field f = Unsafe.class.getDeclaredField("theUnsafe");
            f.setAccessible(true);
            UNSAFE = (Unsafe) f.get(null);
        } catch (Exception failure) { throw new ExceptionInInitializerError(failure); }
    }
    private interface Checked { void run() throws Exception; }
    private static void rejects(Class<? extends Throwable> expected, Checked action) throws Exception {
        try { action.run(); }
        catch (Throwable failure) {
            if (expected.isInstance(failure)) { checks++; return; }
            throw new AssertionError("Expected " + expected.getSimpleName() + ", got " + failure, failure);
        }
        throw new AssertionError("Expected " + expected.getSimpleName());
    }
    private static void check(boolean condition, String reason) {
        if (!condition) throw new AssertionError(reason);
        checks++;
    }
    private static Class<?> type(String name) throws Exception {
        return Class.forName("com.gesher.server." + name);
    }
    private static Field field(Class<?> clazz, String name) throws Exception {
        Field field = clazz.getDeclaredField(name);
        field.setAccessible(true);
        return field;
    }
    private static Object get(Object target, String name) throws Exception {
        return field(target.getClass(), name).get(target);
    }
    private static int grantCount(Object grants) throws Exception {
        int count = 0;
        for (Object table : ((java.util.Map<?, ?>)get(grants, "mGrants")).values()) {
            count += ((java.util.Map<?, ?>)table).size();
        }
        return count;
    }
    private static void set(Object target, String name, Object value) throws Exception {
        field(target.getClass(), name).set(target, value);
    }
    private static Object make(Class<?> clazz, Class<?>[] signature, Object... args) throws Exception {
        Constructor<?> ctor = clazz.getDeclaredConstructor(signature);
        ctor.setAccessible(true);
        return ctor.newInstance(args);
    }
    private static Intent launch(String name) {
        return launch(PKG, name);
    }
    private static Intent launch(String pkg, String name) {
        return new Intent(pkg + "." + name).setComponent(new ComponentName(pkg, pkg + "." + name));
    }
    private static ApkPackage code(String pkg, int uid) throws Exception {
        return code(pkg, uid, 36, false, pkg);
    }
    private static ApkPackage code(String pkg, int uid, int sdk, boolean camera) throws Exception {
        return code(pkg, uid, sdk, camera, pkg);
    }
    private static ApkPackage code(String pkg, int uid, String affinity) throws Exception {
        return code(pkg, uid, 36, false, affinity);
    }
    private static ApkPackage code(String pkg, int uid, int sdk, boolean camera, String affinity) throws Exception {
        String path = "/fixture/" + pkg + "/base.apk";
        PackageImpl parsed = (PackageImpl) PackageImpl.forTesting(pkg, path);
        parsed.setEnabled(true);
        parsed.setTargetSdkVersion(sdk);
        if (camera) parsed.addUsesPermission(new com.android.internal.pm.pkg.component.ParsedUsesPermissionImpl(
                "android.permission.CAMERA", 0, java.util.Set.of()));
        for (String name : List.of("Root", "Middle", "Top", "Other", "Private", "Guarded", "Single",
                "Instance", "Doc", "DocNever", "DocAlways", "NoHistory", "ResetChild", "ClearResetRoot",
                "AffinityDonor", "Reparent", "Hardware")) {
            ParsedActivityImpl activity = new ParsedActivityImpl();
            activity.setPackageName(pkg);
            activity.setName(pkg + "." + name);
            activity.setTaskAffinity(affinity);
            activity.setEnabled(true);
            activity.setExported(!name.equals("Private"));
            if (name.equals("Guarded")) activity.setPermission(sdk < 23
                    ? "android.permission.CAMERA" : "fixture.permission.NOT_GRANTED");
            if (name.equals("Single")) activity.setLaunchMode(ActivityInfo.LAUNCH_SINGLE_TASK);
            if (name.equals("Instance")) activity.setLaunchMode(ActivityInfo.LAUNCH_SINGLE_INSTANCE);
            if (name.equals("Hardware")) activity.setFlags(ActivityInfo.FLAG_HARDWARE_ACCELERATED);
            if (name.equals("NoHistory")) activity.setFlags(ActivityInfo.FLAG_NO_HISTORY);
            if (name.equals("ResetChild")) activity.setFlags(ActivityInfo.FLAG_FINISH_ON_TASK_LAUNCH);
            if (name.equals("ClearResetRoot")) activity.setFlags(ActivityInfo.FLAG_CLEAR_TASK_ON_LAUNCH);
            if (name.equals("AffinityDonor")) activity.setTaskAffinity(affinity + ".donor");
            if (name.equals("Reparent")) activity.setFlags(ActivityInfo.FLAG_ALLOW_TASK_REPARENTING);
            if (name.equals("Doc")) activity.setDocumentLaunchMode(ActivityInfo.DOCUMENT_LAUNCH_INTO_EXISTING);
            if (name.equals("DocNever")) activity.setDocumentLaunchMode(ActivityInfo.DOCUMENT_LAUNCH_NEVER);
            if (name.equals("DocAlways")) activity.setDocumentLaunchMode(ActivityInfo.DOCUMENT_LAUNCH_ALWAYS);
            parsed.addActivity(activity);
        }
        var provider = new com.android.internal.pm.pkg.component.ParsedProviderImpl();
        provider.setName(pkg + ".GrantProvider"); provider.setPackageName(pkg);
        provider.setAuthority(pkg + ".grants"); provider.setEnabled(true);
        provider.setExported(false); provider.setGrantUriPermissions(true);
        provider.setReadPermission(pkg + ".READ_PRIVATE"); parsed.addProvider(provider);
        if (camera) {
            var service = new com.android.internal.pm.pkg.component.ParsedServiceImpl();
            service.setPackageName(pkg); service.setName(pkg + ".ReviewService");
            service.setEnabled(true); service.setExported(true); parsed.addService(service);
            var receiver = new ParsedActivityImpl();
            receiver.setPackageName(pkg); receiver.setName(pkg + ".ReviewReceiver");
            receiver.setEnabled(true); receiver.setExported(true); parsed.addReceiver(receiver);
        }
        parsed.hideAsFinal();
        ApkPackage apk = (ApkPackage) UNSAFE.allocateInstance(ApkPackage.class);
        set(apk, "packageName", pkg);
        set(apk, "parsed", parsed);
        set(apk, "mUid", uid);
        set(apk, "apkPath", path);
        set(apk, "mDataDir", "/fixture/" + pkg + "/data");
        set(apk, "sharedLibraries", field(type("SharedLibraryGraph"), "EMPTY").get(null));
        // Constructed package-manager metadata only; signing verification has its
        // own APK fixtures. The real capability checks still compare this identity.
        set(apk, "mSigningIdentityChecked", true);
        set(apk, "mVerifiedSignatures", new android.content.pm.Signature[]{
                new android.content.pm.Signature(new byte[]{(byte)uid})});
        return apk;
    }
    private static final class AppThread extends IApplicationThread.Default {
        final IBinder binder = new Binder();
        final List<ClientTransaction> transactions = new ArrayList<>();
        Runnable onSchedule;
        @Override public IBinder asBinder() { return binder; }
        @Override public void scheduleTransaction(ClientTransaction t) {
            transactions.add(t);
            if (onSchedule != null) onSchedule.run();
        }
        int launches(Object record) throws Exception {
            return items(LaunchActivityItem.class, record);
        }
        int items(Class<?> kind, Object record) throws Exception {
            IBinder token = record == null ? null : (IBinder)get(record, "token");
            int count = 0;
            for (ClientTransaction transaction : transactions) {
                for (var item : transaction.getTransactionItems()) {
                    IBinder target = item instanceof LaunchActivityItem launch ? launch.getActivityToken()
                            : item instanceof ActivityTransactionItem activity ? activity.getActivityToken() : null;
                    if (kind.isInstance(item) && (token == null || target == token)) count++;
                }
            }
            return count;
        }
        <T extends android.app.servertransaction.ClientTransactionItem> T last(Class<T> kind,
                Object record) throws Exception {
            IBinder token = (IBinder)get(record, "token");
            T found = null;
            for (ClientTransaction transaction : transactions) {
                for (var item : transaction.getTransactionItems()) {
                    IBinder target = item instanceof LaunchActivityItem launch ? launch.getActivityToken()
                            : item instanceof ActivityTransactionItem activity ? activity.getActivityToken() : null;
                    if (kind.isInstance(item) && target == token) {
                        found = kind.cast(item);
                    }
                }
            }
            return found;
        }
    }
    private static final class Harness {
        final Object tasks;
        final Object packages;
        final ApkPackage owner;
        final IActivityManager am;
        final Object process;
        final IActivityTaskManager api;
        final AppThread thread = new AppThread();
        final Class<?> record;
        @SuppressWarnings("unchecked")
        Harness() throws Exception {
            Class<?> pm = type("PackageManagerService"), atm = type("ActivityTaskManagerService");
            record = type("ActivityTaskManagerService$ActivityRecord");
            owner = code(PKG, UID);
            packages = make(pm, new Class<?>[]{Collection.class}, List.of(owner,
                    code(PKG + ".second", UID + 1), code(PKG + ".third", UID + 2)));
            tasks = make(atm, new Class<?>[]{pm}, packages);
            am = (IActivityManager) make(type("ActivityManagerService"),
                    new Class<?>[]{atm, pm, type("NotificationManagerService")},
                    tasks, packages, null);
            Class<?> processType = type("ActivityTaskManagerService$ProcessRecord");
            long original = Binder.clearCallingIdentity();
            try {
                Binder.restoreCallingIdentity(((long)UID << 32) | PID);
                process = make(processType, new Class<?>[]{atm, int.class, IApplicationThread.class},
                        tasks, PID, thread);
            } finally { Binder.restoreCallingIdentity(original); }
            set(process, "packageName", PKG);
            set(process, "processName", PKG);
            set(process, "packageCode", owner);
            // This fixture supplies an already admitted process. Keep its captured
            // choice consistent with the server's actual package setting.
            try { set(process, "separateWindows", com.gesher.app.window.AppWindows.separate(PKG)); }
            catch (NoSuchFieldException oldSource) { /* old records had no captured mode */ }
            set(process, "ready", true);
            ((List<Object>)get(tasks, "mProcesses")).add(process);
            if (!realBinder) { api = (IActivityTaskManager) tasks; return; }
            IBinder target = StandIn.of(IActivityTaskManager.class,
                    (IActivityTaskManager) tasks).asBinder();
            IBinder transport = new Binder() {
                @Override public IInterface queryLocalInterface(String descriptor) { return null; }
                @Override protected boolean onTransact(int code, Parcel request, Parcel reply, int flags)
                        throws RemoteException {
                    return target.transact(code, request, reply, flags);
                }
            };
            api = IActivityTaskManager.Stub.asInterface(transport);
            check(api != tasks && api.asBinder() == transport,
                    "TaskStack calls did not enter the generated AIDL Parcel transport");
        }
        void asApp(Checked action) throws Exception {
            long previous = Binder.clearCallingIdentity();
            try {
                Binder.restoreCallingIdentity(((long)UID << 32) | PID);
                action.run();
                check(Binder.getCallingPid() == PID && Binder.getCallingUid() == UID,
                        "Caller identity was not preserved");
            } finally { Binder.restoreCallingIdentity(previous); }
        }
        @SuppressWarnings("unchecked")
        List<Object> records() throws Exception {
            return (List<Object>) get(tasks, "mActivities");
        }
        Object record(String name) throws Exception {
            return record(PKG, name);
        }
        Object record(String pkg, String name) throws Exception {
            for (Object record : records()) {
                ActivityInfo info = (ActivityInfo) get(record, "info");
                if ((pkg + "." + name).equals(info.name) && !(Boolean)get(record, "finishing")) return record;
            }
            throw new AssertionError("No record for " + name);
        }
        String state(Object activity) throws Exception {
            return get(activity, "state").toString();
        }
        void acknowledge(String method, Object activity) throws Exception {
            Method callback = tasks.getClass().getDeclaredMethod(method, record);
            callback.setAccessible(true);
            callback.invoke(tasks, activity);
        }
        void acknowledgeStopped(Object activity) throws Exception {
            Method callback = tasks.getClass().getDeclaredMethod("activityStopped", record, Bundle.class);
            callback.setAccessible(true);
            callback.invoke(tasks, activity, new Bundle());
        }
        int start(Intent... intents) throws Exception {
            final int[] status = new int[1];
            asApp(() -> status[0] = api.startActivities(thread, PKG, null, intents, new String[intents.length],
                    null, null, 0));
            return status[0];
        }
        int startOne(Intent intent, Object source) throws Exception {
            final int[] status = new int[1];
            asApp(() -> status[0] = api.startActivity(thread, PKG, null, intent, null,
                    source == null ? null : (IBinder)get(source, "token"), null, -1, 0, null, null));
            return status[0];
        }
        void finish(Object activity) throws Exception {
            asApp(() -> check(api.getActivityClientController().finishActivity(
                    (IBinder)get(activity, "token"), 0, null, 0), "Public finish rejected its owner"));
            acknowledge("activityPaused", activity);
        }
        Context context() {
            return new ContextWrapper(null) {
                @Override public String getPackageName() { return PKG; }
                @Override public String getOpPackageName() { return PKG; }
                @Override public String getAttributionTag() { return null; }
                @Override public int getUserId() { return 0; }
                @Override public int getDisplayId() { return Display.DEFAULT_DISPLAY; }
                @Override public android.os.UserHandle getUser() { return android.os.UserHandle.SYSTEM; }
                @Override public ApplicationInfo getApplicationInfo() { return owner.applicationInfo(0); }
                @Override public ContentResolver getContentResolver() { return null; }
                @Override public void startActivities(Intent[] intents, Bundle options) {
                    try {
                        int status = api.startActivities(thread, PKG, null, intents,
                                new String[intents.length], null, options, 0);
                        if (status < 0) throw new AssertionError("Public stack rejected: " + status);
                    } catch (RemoteException failure) { throw new AssertionError(failure); }
                }
            };
        }
    }
    private static void fullStack() throws Exception {
        Harness h = new Harness();
        check(h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                launch("Middle"), launch("Top")) == ActivityManager.START_SUCCESS, "Stack rejected");
        Object root = h.record("Root"), middle = h.record("Middle"), top = h.record("Top");
        check(h.records().size() == 3 && get(root, "taskId").equals(get(middle, "taskId"))
                && get(root, "taskId").equals(get(top, "taskId")), "History lost or split");
        check("INITIALIZING".equals(h.state(root)) && "INITIALIZING".equals(h.state(middle))
                && get(root, "app") == null && get(middle, "app") == null,
                "Opaque parent history was eagerly instantiated or attached");
        check("LAUNCHING".equals(h.state(top)) && h.thread.launches(null) == 1
                && h.thread.launches(top) == 1, "Only the final opaque activity should launch");
        List<ActivityManager.RunningTaskInfo> tasks = h.api.getTasks(1, false, true, Display.DEFAULT_DISPLAY);
        check(tasks.size() == 1 && tasks.get(0).numActivities == 3
                && (PKG + ".Root").equals(tasks.get(0).baseActivity.getClassName())
                && (PKG + ".Top").equals(tasks.get(0).topActivity.getClassName()), "Wrong public task snapshot");
        h.acknowledge("activityResumed", top); h.finish(top);
        check("LAUNCHING".equals(h.state(middle)) && h.thread.launches(middle) == 1
                && h.thread.launches(root) == 0, "Back did not realize only the next history entry");
        h.acknowledge("activityResumed", middle); h.finish(middle);
        check("LAUNCHING".equals(h.state(root)) && h.thread.launches(root) == 1,
                "Second Back did not realize root exactly once");
        h.acknowledge("activityPaused", middle);
        check(h.thread.launches(root) == 1, "Duplicate pause acknowledgement relaunched root");
    }

    private static int startFromCreator(Harness h, String creator,
            java.util.function.BooleanSupplier lifetime, Intent... intents) throws Exception {
        Method start = h.tasks.getClass().getDeclaredMethod("startActivitiesForVerifiedCreator",
                String.class, Intent[].class, String[].class,
                java.util.function.BooleanSupplier.class, Bundle.class);
        start.setAccessible(true);
        return (Integer)start.invoke(h.tasks, creator, intents, new String[intents.length], lifetime, null);
    }

    /** Package publication boundary only; this fixture does not run an APK installer/cache. */
    @SuppressWarnings("unchecked")
    private static void publishFixtureCode(Harness h, String name, ApkPackage replacement) throws Exception {
        java.util.Map<String, ApkPackage> updated = new java.util.LinkedHashMap<>(
                (java.util.Map<String, ApkPackage>)get(h.packages, "mPackages"));
        if (replacement == null) updated.remove(name); else updated.put(name, replacement);
        set(h.packages, "mPackages", updated);
    }

    private static void acceptedHistoryLifetimes() throws Exception {
        String creator = PKG + ".second";
        for (boolean removeCreator : new boolean[]{false, true}) {
            Harness h = new Harness();
            check(startFromCreator(h, creator, () -> true,
                    launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"), launch("Top"))
                    == ActivityManager.START_SUCCESS, "Cross-package creator stack rejected");
            Object root = h.record("Root"), middle = h.record("Middle"), top = h.record("Top");
            check(h.records().size() == 3 && get(root, "taskId").equals(get(top, "taskId"))
                    && get(middle, "taskId").equals(get(top, "taskId")), "Creator history split");
            check(h.thread.launches(top) == 1 && h.thread.launches(middle) == 0,
                    "Creator history did not defer its opaque parents");
            h.acknowledge("activityResumed", top);
            publishFixtureCode(h, creator, removeCreator ? null : code(creator, UID + 1));
            h.finish(top);
            check(h.records().contains(middle) && "LAUNCHING".equals(h.state(middle))
                    && h.thread.launches(middle) == 1 && h.thread.launches(root) == 0,
                    "Accepted target history was erased after creator " + (removeCreator ? "removal" : "update"));
            h.acknowledge("activityResumed", middle); h.finish(middle);
            check("LAUNCHING".equals(h.state(root)) && h.thread.launches(root) == 1,
                    "Second Back lost accepted root after creator retirement");
        }

        Harness retiredTarget = new Harness();
        startFromCreator(retiredTarget, creator, () -> true,
                launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"), launch("Top"));
        Object root = retiredTarget.record("Root"), middle = retiredTarget.record("Middle"),
                top = retiredTarget.record("Top");
        retiredTarget.acknowledge("activityResumed", top);
        publishFixtureCode(retiredTarget, PKG, code(PKG, UID));
        Method cleanup = retiredTarget.tasks.getClass().getDeclaredMethod("finish",
                retiredTarget.record, String.class, int.class, Intent.class);
        cleanup.setAccessible(true);
        cleanup.invoke(retiredTarget.tasks, top, "target-update", 0, null);
        retiredTarget.acknowledge("activityPaused", top);
        check(!retiredTarget.records().contains(root) && !retiredTarget.records().contains(middle)
                && retiredTarget.thread.launches(root) == 0 && retiredTarget.thread.launches(middle) == 0,
                "Creator lease release allowed retired target code to launch");

        Harness beforePublication = new Harness();
        java.util.concurrent.atomic.AtomicBoolean admitted = new java.util.concurrent.atomic.AtomicBoolean(true);
        set(beforePublication.tasks, "mBeforeActivityPublication", (Runnable)() -> admitted.set(false));
        check(startFromCreator(beforePublication, creator, admitted::get,
                launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Top"))
                == ActivityManager.START_CANCELED && beforePublication.records().isEmpty(),
                "History bypassed creator admission before publication");

        Harness ordinary = new Harness();
        set(ordinary.process, "ready", false);
        startFromCreator(ordinary, creator, () -> true, launch("Top").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        check(ordinary.thread.launches(null) == 0 && ordinary.records().size() == 1,
                "Ordinary asynchronous start did not wait for attachment");
        publishFixtureCode(ordinary, creator, code(creator, UID + 1));
        Method attached = ordinary.tasks.getClass().getDeclaredMethod("finishAttachApplication", int.class);
        attached.setAccessible(true); attached.invoke(ordinary.tasks, PID);
        check(ordinary.thread.launches(null) == 0 && ordinary.records().isEmpty(),
                "History lease release changed ordinary async launch admission");
    }

    /** Disabled deferred entries must be removed without creating them or disturbing the top. */
    @SuppressWarnings("unchecked")
    private static void disabledDeferredHistory() throws Exception {
        Harness h = new Harness();
        h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"), launch("Top"));
        Object root = h.record("Root"), middle = h.record("Middle"), top = h.record("Top");
        Method enabled = ApkPackage.class.getDeclaredMethod("setComponentEnabledState", String.class, int.class);
        enabled.setAccessible(true);
        enabled.invoke(h.owner, PKG + ".Middle", 2);
        Class<?> changeType = type("PackageManagerService$EnabledChange");
        Object change = make(changeType, new Class<?>[]{ApkPackage.class}, h.owner);
        ((List<String>)get(change, "components")).add(PKG + ".Middle");
        Method cleanup = h.tasks.getClass().getDeclaredMethod("cleanupDisabledPackageComponents", changeType);
        cleanup.setAccessible(true); cleanup.invoke(h.tasks, change);
        check(!h.records().contains(middle) && h.records().contains(root) && h.records().contains(top),
                "Disabled deferred parent retained or its live siblings were removed");
        check(h.thread.launches(middle) == 0 && h.thread.launches(root) == 0,
                "Disabled parent cleanup eagerly instantiated history");
        enabled.invoke(h.owner, PKG + ".Middle", 1);
        check(!h.records().contains(middle), "Enabling revived a previously removed history entry");
        h.acknowledge("activityResumed", top); h.finish(top);
        check(h.thread.launches(root) == 1 && h.thread.launches(middle) == 0,
                "Back did not skip the disabled/removed deferred parent");
    }

    private static void invalidBatch() throws Exception {
        Harness h = new Harness();
        Intent root = launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        rejects(NullPointerException.class, () -> h.asApp(() -> h.api.startActivities(h.thread,
                PKG, null, null, new String[0], null, null, 0)));
        rejects(NullPointerException.class, () -> h.asApp(() -> h.api.startActivities(h.thread,
                PKG, null, new Intent[]{root}, null, null, null, 0)));
        rejects(IllegalArgumentException.class, () -> h.asApp(() -> h.api.startActivities(h.thread,
                PKG, null, new Intent[]{root, launch("Top")}, new String[1], null, null, 0)));
        check(h.records().isEmpty() && h.thread.transactions.isEmpty(), "Invalid input mutated history");
        check(h.start(root, null, launch("Top")) == ActivityManager.START_SUCCESS
                && h.records().size() == 2, "AOSP null-member filtering changed");
        Harness missing = new Harness();
        check(missing.start(launch("DoesNotExist")) == ActivityManager.START_INTENT_NOT_RESOLVED
                && missing.records().isEmpty(), "Unresolved target reported success");
        missing.start(root, launch("DoesNotExist"));
        // AOSP documents undefined partial history after an unresolved member.
        missing.start(launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK));
        check(get(missing.record("Other"), "batchOwner") == null
                && "LAUNCHING".equals(missing.state(missing.record("Other"))), "Failure leaked publication scope");
    }

    private static void expectUpRecreation(Harness h, Object record, String destinationAffinity,
            boolean expected, String reason) throws Exception {
        long identity = Binder.clearCallingIdentity();
        try {
            Binder.restoreCallingIdentity(((long)UID << 32) | PID);
            IBinder activity = record == null ? new Binder() : (IBinder)get(record, "token");
            if (h.api.getActivityClientController().shouldUpRecreateTask(activity, destinationAffinity) != expected) {
                throw new AssertionError(reason);
            }
        } finally {
            Binder.restoreCallingIdentity(identity);
        }
    }

    private static void taskFlags() throws Exception {
        Harness h = new Harness();
        h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK),
                launch("Top"));
        Object root = h.record("Root"), other = h.record("Other"), top = h.record("Top");
        check(!get(root, "taskId").equals(get(other, "taskId")) && get(other, "taskId").equals(get(top, "taskId")),
                "Later NEW_TASK/MULTIPLE_TASK was forced into the first task");
        check(h.thread.launches(root) == 1 && h.thread.launches(other) == 0 && h.thread.launches(top) == 1,
                "Separate tasks did not realize only their visible tops");
        Harness cross = new Harness();
        cross.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                launch(PKG + ".second", "Root"), launch(PKG + ".third", "Top"));
        Object a = cross.record("Root"), b = cross.record(PKG + ".second", "Root"),
                c = cross.record(PKG + ".third", "Top");
        check(get(a, "taskId").equals(get(b, "taskId")) && !get(b, "taskId").equals(get(c, "taskId")),
                "Different-UID predecessor became the next source");
        check((((Intent)get(c, "intent")).getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0,
                "Different-UID successor lost AOSP NEW_TASK");
        Harness clear = new Harness();
        clear.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Top"));
        Object oldRoot = clear.record("Root"), oldTop = clear.record("Top");
        clear.acknowledge("activityResumed", oldTop);
        int task = (Integer)get(oldRoot, "taskId");
        clear.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK),
                launch("Middle"));
        check(!clear.records().contains(oldRoot) && (Boolean)get(oldTop, "finishing")
                && (Integer)get(clear.record("Root"), "taskId") == task, "CLEAR_TASK retained old history");
        clear.acknowledge("activityPaused", oldTop);
        check("LAUNCHING".equals(clear.state(clear.record("Middle")))
                && clear.thread.launches(clear.record("Root")) == 0, "Replacement eagerly launched root");
        for (boolean singleTop : new boolean[]{false, true}) {
            Harness same = new Harness();
            same.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"),
                    launch("Root").addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP
                            | (singleTop ? Intent.FLAG_ACTIVITY_SINGLE_TOP : 0)));
            check(same.records().size() == 1 && same.thread.launches(same.record("Root")) == 1
                    && same.thread.launches(null) == 1, "CLEAR_TOP failed to replace/reuse deferred history");
        }
        Harness reuse = new Harness();
        reuse.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Top"));
        Object retainedRoot = reuse.record("Root"), retainedTop = reuse.record("Top");
        reuse.acknowledge("activityResumed", retainedTop);
        reuse.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        check(reuse.records().size() == 2 && reuse.record("Root") == retainedRoot
                && reuse.record("Top") == retainedTop && reuse.thread.launches(null) == 1,
                "NEW_TASK duplicated its existing matching task root");
        Harness reorder = new Harness();
        reorder.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"),
                launch("Root").addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT));
        check(reorder.records().size() == 2 && reorder.records().get(1) == reorder.record("Root")
                && reorder.thread.launches(null) == 1 && reorder.thread.launches(reorder.record("Root")) == 1,
                "REORDER_TO_FRONT duplicated/instantiated the wrong history entry");
        Harness document = new Harness();
        Intent doc = launch("Doc").setData(android.net.Uri.parse("content://fixture/document/1"));
        document.start(doc, launch("Top"));
        Object docRoot = document.record("Doc"), docTop = document.record("Top");
        document.acknowledge("activityResumed", docTop);
        expectUpRecreation(document, docTop, PKG, false,
                "A child in a document task can navigate within that task");
        document.start(doc);
        check(document.record("Doc") == docRoot && (Boolean)get(docTop, "finishing"),
                "document intoExisting did not clear to its existing root");
        document.acknowledge("activityPaused", docTop);
        check(document.thread.launches(docRoot) == 1, "Document root was not realized after foreground pause");
        // Task.shouldUpRecreateTaskLocked: with no task below the document, finishing it
        // is what Up does; Android does not rebuild a parent stack.
        expectUpRecreation(document, docRoot, PKG, false,
                "A document root with no preceding task finishes instead of rebuilding");
        document.start(new Intent(doc).setData(android.net.Uri.parse("content://fixture/document/2")));
        check(document.api.getTasks(10, false, true, Display.DEFAULT_DISPLAY).size() == 2,
                "Different document data reused the previous document task");
        Object nextDocRoot = document.records().get(document.records().size() - 1);
        expectUpRecreation(document, nextDocRoot, PKG, false,
                "A document root above a task of the same affinity can return to it");
        expectUpRecreation(document, nextDocRoot, PKG + ".other", true,
                "A different destination affinity must rebuild even with a same-affinity predecessor");
        System.out.println("TaskStack Up recreation contracts passed");
        Harness single = new Harness();
        single.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Single"), launch("Top"));
        Object unique = single.record("Single"), above = single.record("Top");
        single.acknowledge("activityResumed", above);
        single.start(launch("Single"));
        check(single.record("Single") == unique && (Boolean)get(above, "finishing"),
                "singleTask failed to reuse its existing task/instance");
        single.acknowledge("activityPaused", above);
        check(single.thread.launches(unique) == 1 && single.thread.launches(single.record("Root")) == 0,
                "singleTask realized unrelated parent history");
        Harness options = new Harness();
        options.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        Object optionRoot = options.record("Root");
        options.acknowledge("activityResumed", optionRoot);
        int requestedTask = (Integer)get(optionRoot, "taskId");
        ActivityOptions launchOptions = ActivityOptions.makeBasic().setShareIdentityEnabled(true);
        launchOptions.setLaunchTaskId(requestedTask);
        rejects(SecurityException.class, () -> options.asApp(() -> options.api.startActivities(options.thread, PKG, null,
                new Intent[]{launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK), launch("Top")},
                new String[2], null, launchOptions.toBundle(), 0)));
        check(options.records().size() == 1, "Unauthorized task options published a stack prefix");
        long systemIdentity = Binder.clearCallingIdentity();
        try {
            options.api.startActivities(null, "android", null,
                    new Intent[]{launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK), launch("Top")},
                    new String[2], null, launchOptions.toBundle(), 0);
        } finally { Binder.restoreCallingIdentity(systemIdentity); }
        Object optionParent = options.record("Other"), optionTop = options.record("Top");
        check((Integer)get(optionParent, "taskId") != requestedTask
                && (Integer)get(optionTop, "taskId") == requestedTask,
                "Top-only launchTaskId was applied to every stack member");
        java.util.Map<?, ?> parentCallers = (java.util.Map<?, ?>)get(get(optionParent, "callerState"), "callers");
        java.util.Map<?, ?> topCallers = (java.util.Map<?, ?>)get(get(optionTop, "callerState"), "callers");
        check(!(Boolean)get(parentCallers.values().iterator().next(), "shareIdentity")
                && (Boolean)get(topCallers.values().iterator().next(), "shareIdentity"),
                "Top-only identity sharing disclosed the source to parent history");
    }

    /** A singleInstance task stays exclusive even when ordinary activities share its affinity. */
    private static void singleInstanceTaskIsolation() throws Exception {
        Harness h = new Harness();
        check(h.start(launch("Instance"), launch("Root"), launch("Top"))
                        == ActivityManager.START_SUCCESS,
                "A stack starting with a singleInstance activity was rejected");
        Object instance = h.record("Instance");
        Object root = h.record("Root");
        Object top = h.record("Top");
        int isolatedTaskId = (Integer)get(instance, "taskId");
        int ordinaryTaskId = (Integer)get(root, "taskId");
        check(isolatedTaskId != ordinaryTaskId && ordinaryTaskId == (Integer)get(top, "taskId"),
                "The same-affinity stack joined the singleInstance task");
        check(h.thread.launches(instance) == 1 && h.thread.launches(root) == 0
                        && h.thread.launches(top) == 1,
                "The stack did not realize the top of each independent task");

        h.startOne(launch("Instance"), null);
        check(h.record("Instance") == instance && h.records().size() == 3,
                "Relaunching singleInstance created another instance or displaced ordinary history");
        h.startOne(launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), instance);
        check((Integer)get(h.record("Other"), "taskId") == ordinaryTaskId,
                "NEW_TASK from singleInstance failed to reuse the eligible same-affinity task");
    }

    /** Ordinary starts must reuse tasks even when no startActivities batch is active. */
    private static void ordinaryTaskReuse() throws Exception {
        for (String state : List.of("resumed", "stopped", "pausing")) {
            Harness h = new Harness();
            check(h.startOne(launch("Single").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null)
                    == ActivityManager.START_SUCCESS, "Ordinary singleTask launch rejected");
            Object target = h.record("Single");
            Object token = get(target, "token"), process = get(target, "app");
            int taskId = (Integer)get(target, "taskId");
            h.acknowledge("activityResumed", target);
            h.acknowledge("activityIdle", target);
            if (!state.equals("resumed")) {
                h.asApp(() -> check(h.api.getActivityClientController().moveActivityTaskToBack(
                        (IBinder)token, true), "Ordinary reuse setup did not minimize its task"));
                if (state.equals("stopped")) {
                    h.acknowledge("activityPaused", target);
                    h.acknowledgeStopped(target);
                    check("STOPPED".equals(h.state(target)), "Ordinary reuse setup did not stop");
                }
            }
            int resumes = h.thread.items(ResumeActivityItem.class, target);
            check(h.startOne(launch("Single").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    .putExtra("request", state), null) == ActivityManager.START_DELIVERED_TO_TOP,
                    "Ordinary " + state + " singleTask launch did not reuse its existing task");
            check(h.records().size() == 1 && h.record("Single") == target
                    && get(target, "token") == token && get(target, "app") == process
                    && (Integer)get(target, "taskId") == taskId && h.thread.launches(null) == 1,
                    "Ordinary " + state + " reuse replaced the Activity, task, token or process");
            NewIntentItem delivery = h.thread.last(NewIntentItem.class, target);
            check(delivery != null && h.thread.items(NewIntentItem.class, target) == 1,
                    "Ordinary " + state + " reuse did not deliver exactly one new Intent");
            List<?> payload = (List<?>)get(delivery, "mIntents");
            check(payload.size() == 1 && state.equals(((Intent)payload.get(0)).getStringExtra("request")),
                    "Ordinary reuse lost the caller's new Intent payload");
            if (state.equals("pausing")) {
                check("PAUSING".equals(h.state(target))
                        && h.thread.items(ResumeActivityItem.class, target) == resumes,
                        "Ordinary reuse resumed before the pending pause acknowledgement");
                h.acknowledge("activityPaused", target);
            }
            if (state.equals("resumed")) {
                check("RESUMED".equals(h.state(target)) && (Boolean)get(delivery, "mResume")
                        && h.thread.items(ResumeActivityItem.class, target) == resumes,
                        "Already resumed reuse lost the NewIntentItem implicit resume or duplicated it");
            } else {
                check("RESUMING".equals(h.state(target)) && !(Boolean)get(delivery, "mResume")
                        && h.thread.items(ResumeActivityItem.class, target) == resumes + 1,
                        "Ordinary reuse moved task recency without resuming its stopped Activity");
                h.acknowledge("activityResumed", target);
            }
            h.asApp(() -> {
                ActivityManager.RecentTaskInfo visible = appTask(h.api.getAppTasks(PKG).get(0)).getTaskInfo();
                check(visible.taskId == taskId && visible.isVisible && visible.isFocused
                        && visible.numActivities == 1,
                        "Ordinary restored task is not the focused visible original task");
            });
        }
    }

    /** Match Launcher.startActivityAndWait without a synthetic task-selection API. */
    private static void ordinaryWaitReuse() throws Exception {
        Harness h = new Harness();
        h.startOne(launch("Single").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
        Object original = h.record("Single");
        h.acknowledge("activityResumed", original); h.acknowledge("activityIdle", original);
        // Explicitly complete real queued launches/resumes, including an erroneous new
        // launch in the negative control. This keeps waitForStarted bounded without
        // mutating task selection, record identity or the launch result.
        h.thread.onSchedule = () -> {
            try {
                for (Object activity : new ArrayList<>(h.records())) {
                    if (h.state(activity).equals("LAUNCHING") || h.state(activity).equals("RESUMING")) {
                        h.acknowledge("activityResumed", activity);
                        h.acknowledge("activityIdle", activity);
                    }
                }
            } catch (Exception failure) { throw new AssertionError(failure); }
        };
        h.asApp(() -> {
            android.app.WaitResult result = h.api.startActivityAndWait(h.thread, PKG, null,
                    launch("Single").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null, null,
                    null, -1, 0, null, null, 0);
            check(result.result == ActivityManager.START_DELIVERED_TO_TOP && !result.timeout
                    && result.who.equals(launch("Single").getComponent()),
                    "startActivityAndWait did not report completion of the reused target");
        });
        check(h.records().size() == 1 && h.record("Single") == original
                && h.thread.launches(null) == 1 && h.thread.items(NewIntentItem.class, original) == 1,
                "startActivityAndWait recreated an existing singleTask Activity");
    }

    /** A cross-task singleTask launch must pause its live covering Activity before resume. */
    private static void ordinaryClearTop() throws Exception {
        Harness h = new Harness();
        h.startOne(launch("Single").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
        Object original = h.record("Single");
        h.acknowledge("activityResumed", original);
        h.startOne(launch("Middle"), original);
        Object above = h.record("Middle");
        h.acknowledge("activityPaused", original);
        h.acknowledge("activityResumed", above); h.acknowledge("activityIdle", above);
        h.acknowledgeStopped(original);
        h.startOne(launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                | Intent.FLAG_ACTIVITY_MULTIPLE_TASK), null);
        Object other = h.record("Other"); h.acknowledge("activityResumed", other);
        int resumes = h.thread.items(ResumeActivityItem.class, original);
        check(h.startOne(launch("Single"), other) == ActivityManager.START_DELIVERED_TO_TOP,
                "Cross-task singleTask launch ignored its manifest's task reuse");
        check(h.record("Single") == original && h.thread.launches(original) == 1
                && h.thread.items(NewIntentItem.class, original) == 1 && live(h, other)
                && (Boolean)get(above, "finishing") && "PAUSING".equals(h.state(above)),
                "singleTask CLEAR_TOP did not retain its target and finish only its covering Activity");
        check("STOPPED".equals(h.state(original))
                && h.thread.items(ResumeActivityItem.class, original) == resumes,
                "singleTask destination resumed before its covering Activity paused");
        h.acknowledge("activityPaused", above);
        check("RESUMING".equals(h.state(original))
                && h.thread.items(ResumeActivityItem.class, original) == resumes + 1,
                "singleTask destination did not resume after CLEAR_TOP's pause acknowledgement");
        h.acknowledge("activityPaused", above);
        check(h.thread.items(ResumeActivityItem.class, original) == resumes + 1,
                "Duplicate CLEAR_TOP acknowledgement resumed the target twice");
    }

    private static void ordinaryRootAndMultipleTasks() throws Exception {
        Harness h = new Harness();
        h.startOne(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
        Object root = h.record("Root"); h.acknowledge("activityResumed", root);
        h.startOne(launch("Top"), root);
        Object top = h.record("Top"); h.acknowledge("activityPaused", root);
        h.acknowledge("activityResumed", top); h.acknowledge("activityIdle", top);
        h.acknowledgeStopped(root);
        h.asApp(() -> check(h.api.getActivityClientController().moveActivityTaskToBack(
                (IBinder)get(top, "token"), true), "Root reuse setup did not hide its task"));
        h.acknowledge("activityPaused", top); h.acknowledgeStopped(top);
        int resumes = h.thread.items(ResumeActivityItem.class, top);
        check(h.startOne(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null)
                == ActivityManager.START_TASK_TO_FRONT, "Matching NEW_TASK did not bring existing history forward");
        check(h.records().size() == 2 && h.record("Root") == root && h.record("Top") == top
                && h.thread.launches(null) == 2 && h.thread.items(NewIntentItem.class, null) == 0
                && h.thread.items(ResumeActivityItem.class, top) == resumes + 1,
                "Matching NEW_TASK duplicated its root, delivered an unrelated Intent or failed to resume its top");
        h.acknowledge("activityResumed", top);
        check(h.startOne(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                | Intent.FLAG_ACTIVITY_MULTIPLE_TASK), null) == ActivityManager.START_SUCCESS,
                "Explicit MULTIPLE_TASK failed to create a separate task");
        check(h.records().size() == 3 && h.api.getTasks(10, false, true, Display.DEFAULT_DISPLAY).size() == 2
                && h.thread.launches(null) == 3 && live(h, root) && live(h, top),
                "Task reuse consumed MULTIPLE_TASK or retired the original task");
    }

    private static void ordinaryAffinityOwner() throws Exception {
        String peerPackage = PKG + ".second";
        for (boolean sharedUid : new boolean[]{true, false}) {
            Harness h = new Harness();
            ApkPackage peer = code(peerPackage, sharedUid ? UID : UID + 1, PKG);
            publishFixtureCode(h, peerPackage, peer);
            check(h.startOne(launch(peerPackage, "Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null)
                    == ActivityManager.START_SUCCESS, "Could not start the peer's task");
            Object existing = h.record(peerPackage, "Root");
            check(h.startOne(launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null)
                    == ActivityManager.START_SUCCESS, "Could not launch the matching affinity");
            Object destination = h.record("Other");
            check(get(existing, "taskId").equals(get(destination, "taskId")) == sharedUid,
                    sharedUid ? "Same-UID activities with matching affinity did not reuse the task"
                            : "An unrelated UID's matching affinity changed task ownership");
            check(live(h, existing) && live(h, destination), "Affinity lookup retired a live history record");
        }
    }

    private static void launcherResetTask() throws Exception {
        Intent launcher = Intent.makeMainActivity(new ComponentName(PKG, PKG + ".Root"));
        launcher.setFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        Intent reset = new Intent(launcher).addFlags(Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED);
        for (boolean replyChain : new boolean[]{false, true}) {
            Harness h = new Harness();
            h.startOne(launcher, null);
            Object root = h.record("Root"); h.acknowledge("activityResumed", root);
            h.startOne(launch("Middle"), root);
            Object middle = h.record("Middle"); h.acknowledge("activityPaused", root);
            h.acknowledge("activityResumed", middle); h.acknowledge("activityIdle", middle);
            h.acknowledgeStopped(root);
            h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null, launch("ResetChild"), null,
                    (IBinder)get(middle, "token"), "reset-owner", 75, 0, null, null)
                    == ActivityManager.START_SUCCESS, "Could not start finishOnTaskLaunch Activity"));
            Object child = h.record("ResetChild"); h.acknowledge("activityPaused", middle);
            h.acknowledge("activityResumed", child); h.acknowledge("activityIdle", child);
            h.acknowledgeStopped(middle);
            Object top = child;
            if (replyChain) {
                h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null, launch("Top"), null,
                        (IBinder)get(child, "token"), "child-reply", 76, 0, null, null)
                        == ActivityManager.START_SUCCESS, "Could not start reset child's reply Activity"));
                top = h.record("Top"); h.acknowledge("activityPaused", child);
                h.acknowledge("activityResumed", top); h.acknowledge("activityIdle", top);
                h.acknowledgeStopped(child);
            }
            int resumes = h.thread.items(ResumeActivityItem.class, middle);
            int launches = h.thread.launches(null);
            check(h.startOne(launcher, null) == ActivityManager.START_TASK_TO_FRONT && live(h, top)
                    && live(h, child), "Matching NEW_TASK without RESET finished launch history");
            check(h.startOne(reset, null) == ActivityManager.START_TASK_TO_FRONT && !live(h, child)
                    && !live(h, top), "Matching launcher reset retained finishOnTaskLaunch history");
            check("PAUSING".equals(h.state(top)) && h.thread.items(ResumeActivityItem.class, middle) == resumes
                    && h.thread.items(NewIntentItem.class, root) == 0,
                    "Launcher reset skipped the outgoing pause or redelivered the root Intent");
            h.acknowledge("activityPaused", top);
            check(live(h, root) && live(h, middle) && "RESUMING".equals(h.state(middle))
                    && h.thread.items(ResumeActivityItem.class, middle) == resumes + 1
                    && h.thread.launches(null) == launches, "Launcher reset recreated retained history");
            ActivityResultItem cancellation = h.thread.last(ActivityResultItem.class, middle);
            check(cancellation != null, "Reset did not send a result to the retained recipient");
            List<?> results = (List<?>)get(cancellation, "mResultInfoList");
            check(results != null && results.size() == 1, "Reset lost the retained recipient's result route");
            android.app.ResultInfo result = (android.app.ResultInfo)results.get(0);
            check(result.mResultCode == android.app.Activity.RESULT_CANCELED && result.mRequestCode == 75
                    && "reset-owner".equals(result.mResultWho) && result.mData == null,
                    "Reset did not cancel the pending Activity result");
        }
    }

    private static void launcherClearTaskOnLaunch() throws Exception {
        for (boolean clear : new boolean[]{true, false}) {
            Harness h = new Harness();
            String rootName = clear ? "ClearResetRoot" : "Root";
            String middleName = clear ? "Middle" : "ClearResetRoot";
            Intent launcher = Intent.makeMainActivity(new ComponentName(PKG, PKG + "." + rootName))
                    .setFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            Intent reset = new Intent(launcher).addFlags(Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED);
            h.startOne(launcher, null);
            Object root = h.record(rootName); h.acknowledge("activityResumed", root);
            h.startOne(launch(middleName), root);
            Object middle = h.record(middleName); h.acknowledge("activityPaused", root);
            h.acknowledge("activityResumed", middle); h.acknowledge("activityIdle", middle);
            h.acknowledgeStopped(root);
            h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null, launch("Top"), null,
                    (IBinder)get(middle, "token"), "middle-reply", 77, 0, null, null)
                    == ActivityManager.START_SUCCESS, "Could not start child of clearTaskOnLaunch history"));
            Object top = h.record("Top"); h.acknowledge("activityPaused", middle);
            h.acknowledge("activityResumed", top); h.acknowledge("activityIdle", top);
            h.acknowledgeStopped(middle);
            int resumes = h.thread.items(ResumeActivityItem.class, root);
            int launches = h.thread.launches(null);
            check(h.startOne(launcher, null) == ActivityManager.START_TASK_TO_FRONT
                    && live(h, middle) && live(h, top), "Launch without RESET cleared task history");
            check(h.startOne(reset, null) == ActivityManager.START_TASK_TO_FRONT && live(h, root),
                    "Launcher reset failed to retain the original root");
            if (clear) {
                check(!live(h, middle) && !live(h, top) && "PAUSING".equals(h.state(top))
                        && h.thread.items(ResumeActivityItem.class, root) == resumes,
                        "clearTaskOnLaunch retained above-root records or skipped the outgoing pause");
                h.acknowledge("activityPaused", top);
                check("RESUMING".equals(h.state(root))
                        && h.thread.items(ResumeActivityItem.class, root) == resumes + 1,
                        "clearTaskOnLaunch did not resume its retained root");
            } else {
                check(live(h, middle) && live(h, top) && "RESUMED".equals(h.state(top)),
                        "clearTaskOnLaunch on a non-root Activity cleared the task");
            }
            check(h.thread.launches(null) == launches && h.thread.items(NewIntentItem.class, root) == 0,
                    "Launcher reset duplicated the root Activity or redelivered its Intent");
        }

        Harness h = new Harness();
        Intent launcher = Intent.makeMainActivity(new ComponentName(PKG, PKG + ".ClearResetRoot"))
                .setFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        h.startOne(launcher, null);
        Object root = h.record("ClearResetRoot"); h.acknowledge("activityResumed", root);
        h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null, launch("Top"), null,
                (IBinder)get(root, "token"), "root-reply", 78, 0, null, null)
                == ActivityManager.START_SUCCESS, "Could not start the root's reply Activity"));
        Object top = h.record("Top"); h.acknowledge("activityPaused", root);
        h.acknowledge("activityResumed", top);
        check(h.startOne(new Intent(launcher).addFlags(Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED), null)
                == ActivityManager.START_TASK_TO_FRONT && live(h, top) && "RESUMED".equals(h.state(top))
                && h.thread.items(ActivityResultItem.class, root) == 0,
                "clearTaskOnLaunch canceled a reply owed to the retained root");
    }

    private static void launcherClearIncomingAffinity() throws Exception {
        Harness h = new Harness();
        h.startOne(launch("AffinityDonor").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
        Object donor = h.record("AffinityDonor"); h.acknowledge("activityResumed", donor);
        h.startOne(launch("Reparent"), donor);
        Object child = h.record("Reparent"); h.acknowledge("activityPaused", donor);
        h.acknowledge("activityResumed", child); h.acknowledge("activityIdle", child);
        h.acknowledgeStopped(donor);
        h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null, launch("Top"), null,
                (IBinder)get(child, "token"), "donor-reply", 80, 0, null, null)
                == ActivityManager.START_SUCCESS, "Donor reply activity did not start"));
        Object reply = h.record("Top"); h.acknowledge("activityPaused", child);
        h.acknowledge("activityResumed", reply); h.acknowledge("activityIdle", reply);
        h.acknowledgeStopped(child);
        Intent launcher = Intent.makeMainActivity(new ComponentName(PKG, PKG + ".ClearResetRoot"))
                .setFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        h.startOne(launcher, null);
        Object target = h.record("ClearResetRoot"); h.acknowledge("activityResumed", target);
        check(!get(donor, "taskId").equals(get(target, "taskId")), "Fixture did not create lower donor task");
        check(h.startOne(launcher, null) == ActivityManager.START_TASK_TO_FRONT
                && live(h, child) && live(h, reply), "Ordinary launcher intent cleared a lower task");
        check(h.startOne(new Intent(launcher).addFlags(Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED), null)
                == ActivityManager.START_TASK_TO_FRONT, "Forced reset did not reuse its target");
        check(live(h, target) && live(h, donor) && !live(h, child) && !live(h, reply)
                && "PAUSING".equals(h.state(reply)), "Forced reset left incoming affinity history");
        check(h.thread.items(ActivityResultItem.class, child) == 0,
                "Forced reset sent a result to a sibling finishing in the same group");
        h.acknowledge("activityPaused", reply);
        check(h.thread.launches(target) == 1 && h.thread.launches(donor) == 1,
                "Forced reset recreated a retained root");
    }

    private static void launcherResetDocumentSuffix() throws Exception {
        Intent launcher = Intent.makeMainActivity(new ComponentName(PKG, PKG + ".Root"))
                .setFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        Intent reset = new Intent(launcher).addFlags(Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED);
        Harness h = new Harness();
        h.startOne(launcher, null);
        Object root = h.record("Root"); h.acknowledge("activityResumed", root);
        h.startOne(launch("Middle"), root);
        Object middle = h.record("Middle"); h.acknowledge("activityPaused", root);
        h.acknowledge("activityResumed", middle); h.acknowledge("activityIdle", middle);
        h.acknowledgeStopped(root);
        h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null,
                launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_DOCUMENT), null,
                (IBinder)get(middle, "token"), "document-suffix", 79, 0, null, null)
                == ActivityManager.START_SUCCESS, "Could not start document with a retained result route"));
        Object document = h.record("Other"); h.acknowledge("activityPaused", middle);
        h.acknowledge("activityResumed", document); h.acknowledge("activityIdle", document);
        h.acknowledgeStopped(middle);
        check(get(document, "taskId").equals(get(middle, "taskId")) && get(document, "resultTo") == middle,
                "Document launch for result detached from its task");
        h.startOne(launch("Top"), document);
        Object top = h.record("Top"); h.acknowledge("activityPaused", document);
        h.acknowledge("activityResumed", top); h.acknowledge("activityIdle", top);
        h.acknowledgeStopped(document);
        int resumes = h.thread.items(ResumeActivityItem.class, middle);
        int launches = h.thread.launches(null);
        check(h.startOne(launcher, null) == ActivityManager.START_TASK_TO_FRONT
                        && live(h, document) && live(h, top),
                "Matching launch without RESET finished the document suffix");
        check(h.startOne(reset, null) == ActivityManager.START_TASK_TO_FRONT
                        && live(h, middle) && !live(h, document) && !live(h, top),
                "Launcher reset failed to clear the document and all activities above it");
        check("PAUSING".equals(h.state(top)) && h.thread.items(ResumeActivityItem.class, middle) == resumes,
                "Launcher reset resumed the return destination before the top activity paused");
        h.acknowledge("activityPaused", top);
        check(live(h, root) && "RESUMING".equals(h.state(middle))
                        && h.thread.items(ResumeActivityItem.class, middle) == resumes + 1
                        && h.thread.launches(null) == launches,
                "Launcher reset did not resume the existing activity below the document");
        ActivityResultItem cancellation = h.thread.last(ActivityResultItem.class, middle);
        check(cancellation != null && h.thread.items(ActivityResultItem.class, middle) == 1,
                "Expected one cancellation to the retained recipient");
        List<?> results = (List<?>)get(cancellation, "mResultInfoList");
        check(results != null && results.size() == 1, "Launcher reset lost the cleared document result");
        android.app.ResultInfo result = (android.app.ResultInfo)results.get(0);
        check(result.mResultCode == android.app.Activity.RESULT_CANCELED && result.mRequestCode == 79
                        && "document-suffix".equals(result.mResultWho) && result.mData == null,
                "Launcher reset did not cancel the cleared document's pending result");
    }

    /** A NEW_TASK result request is canceled; its new/reused destination owns no result route. */
    private static void ordinaryNewTaskResult() throws Exception {
        for (String name : List.of("Other", "Single", "Instance")) {
            Harness h = new Harness();
            h.startOne(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
            Object source = h.record("Root"); h.acknowledge("activityResumed", source);
            Intent target = launch(name).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null, target, null,
                    (IBinder)get(source, "token"), "result-owner", 73, 0, null, null) >= 0,
                    "NEW_TASK for-result start rejected"));
            Object destination = h.record(name);
            check(get(destination, "resultTo") == null,
                    "NEW_TASK target retained a result route across tasks");
            ActivityResultItem item = h.thread.last(ActivityResultItem.class, source);
            check(item != null && h.thread.items(ActivityResultItem.class, source) == 1,
                    "NEW_TASK did not deliver exactly one canceled result to its source");
            List<?> results = (List<?>)get(item, "mResultInfoList");
            android.app.ResultInfo result = (android.app.ResultInfo)results.get(0);
            check(results.size() == 1 && result.mResultCode == android.app.Activity.RESULT_CANCELED
                    && result.mRequestCode == 73 && "result-owner".equals(result.mResultWho)
                    && result.mData == null, "NEW_TASK cancellation lost the original result recipient");
        }
    }

    /** A manifest singleton does not cancel an ordinary caller's result request. */
    private static void ordinarySingletonResult() throws Exception {
        for (String name : List.of("Single", "Instance")) {
            for (boolean existing : name.equals("Instance") ? new boolean[]{false, true}
                      : new boolean[]{false}) {
                Harness h = new Harness();
                Object previous = null;
                if (existing) {
                    h.startOne(launch(name), null);
                    previous = h.record(name); h.acknowledge("activityResumed", previous);
                }
                h.startOne(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
                Object source = h.record("Root"); h.acknowledge("activityResumed", source);
                h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null, launch(name), null,
                        (IBinder)get(source, "token"), "singleton-result", 74, 0, null, null)
                        == ActivityManager.START_SUCCESS, "Singleton for-result start rejected"));
                if (previous != null) {
                    check((Boolean)get(previous, "finishing"),
                            "Result launch left another live singleInstance in its previous task");
                    h.acknowledge("activityPaused", previous);
                }
                Object destination = h.record(name);
                check(get(destination, "resultTo") == source
                                && get(destination, "taskId").equals(get(source, "taskId")),
                        "Manifest singleton detached a for-result launch from its source");
                check(h.thread.items(ActivityResultItem.class, source) == 0,
                        "Manifest singleton canceled the result before completion");
                h.acknowledge("activityPaused", source);
                h.acknowledge("activityResumed", destination);
                Intent reply = new Intent("fixture.singleton.reply").putExtra("completed", name);
                h.asApp(() -> check(h.api.getActivityClientController().finishActivity(
                        (IBinder)get(destination, "token"), android.app.Activity.RESULT_OK, reply, 0),
                        "Singleton completion rejected its owner"));
                h.acknowledge("activityPaused", destination);
                ActivityResultItem item = h.thread.last(ActivityResultItem.class, source);
                check(item != null && h.thread.items(ActivityResultItem.class, source) == 1,
                        "Singleton completion did not deliver exactly one result");
                List<?> results = (List<?>)get(item, "mResultInfoList");
                android.app.ResultInfo result = (android.app.ResultInfo)results.get(0);
                check(results.size() == 1 && result.mResultCode == android.app.Activity.RESULT_OK
                                && result.mRequestCode == 74 && "singleton-result".equals(result.mResultWho)
                                && result.mData != null
                                && "fixture.singleton.reply".equals(result.mData.getAction())
                                && name.equals(result.mData.getStringExtra("completed")),
                        "Singleton completion lost its recipient, request code or result data");
            }
        }
    }

    /** A singleInstance source still sends child launches outside its exclusive task. */
    private static void ordinarySingleInstanceSource() throws Exception {
        Harness h = new Harness();
        h.startOne(launch("Instance"), null);
        Object source = h.record("Instance"); h.acknowledge("activityResumed", source);
        check(h.startOne(launch("Other"), source) == ActivityManager.START_SUCCESS,
                "SingleInstance child start rejected");
        Object destination = h.record("Other");
        check(!get(destination, "taskId").equals(get(source, "taskId"))
                        && get(destination, "resultTo") == null,
                "Implicit child launch joined a singleInstance source task");
    }

    /** Launch transactions preserve both the software and accelerated Canvas contracts. */
    private static void ordinaryRenderingFlags() throws Exception {
        for (String name : List.of("Root", "Hardware")) {
            Harness h = new Harness();
            h.startOne(launch(name), null);
            Object record = h.record(name);
            LaunchActivityItem item = h.thread.last(LaunchActivityItem.class, record);
            ActivityInfo declared = (ActivityInfo)get(record, "info");
            ActivityInfo delivered = (ActivityInfo)get(item, "mInfo");
            int flag = ActivityInfo.FLAG_HARDWARE_ACCELERATED;
            check((delivered.flags & flag) == (declared.flags & flag)
                            && ((delivered.flags & flag) != 0) == name.equals("Hardware"),
                    "Launch transaction changed the activity's declared Canvas rendering mode");
        }
    }

    private static void ordinaryReuseAdmission() throws Exception {
        for (boolean callerRetired : new boolean[]{false, true}) {
            Harness h = new Harness();
            h.startOne(launch("Single").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
            Object original = h.record("Single"); h.acknowledge("activityResumed", original);
            set(h.tasks, "mBeforeActivityPublication", (Runnable)() -> {
                try {
                    if (callerRetired) set(h.process, "exiting", true);
                    else publishFixtureCode(h, PKG, code(PKG, UID));
                } catch (Exception failure) { throw new AssertionError(failure); }
            });
            check(h.startOne(launch("Single").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null)
                    == ActivityManager.START_CANCELED, "Retired ordinary launch admission was reused");
            check(h.records().size() == 1 && h.record("Single") == original
                    && h.thread.launches(null) == 1 && h.thread.items(NewIntentItem.class, original) == 0,
                    "Rejected ordinary reuse mutated task identity or delivered a new Intent");
        }
    }

    /** NEW_DOCUMENT must not implicitly detach a startActivityForResult from its source. */
    private static void ordinaryDocumentResult() throws Exception {
        Harness h = new Harness();
        h.startOne(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
        Object source = h.record("Root"); h.acknowledge("activityResumed", source);
        h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null,
                launch("Doc").setData(android.net.Uri.parse("content://fixture/document/result")),
                null, (IBinder)get(source, "token"), "document-result", 91, 0, null, null)
                == ActivityManager.START_SUCCESS, "Document for-result start rejected"));
        Object document = h.record("Doc");
        int flags = ((Intent)get(document, "intent")).getFlags();
        check((flags & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0
                && (flags & Intent.FLAG_ACTIVITY_NEW_TASK) == 0
                && get(document, "resultTo") == source
                && get(document, "taskId").equals(get(source, "taskId")),
                "Document mode detached a for-result launch into a new task");
        check(h.thread.items(ActivityResultItem.class, source) == 0,
                "Document mode canceled a valid same-task result request");
    }

    /** The admitted chooser capability still owns a fresh authenticator Activity's completion. */
    @SuppressWarnings("unchecked")
    private static void ordinaryAuthenticatorCompletion() throws Exception {
        for (boolean reorder : new boolean[]{false, true}) {
            Harness h = new Harness();
            h.startOne(launch("Single").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
            Object original = h.record("Single"); h.acknowledge("activityResumed", original);
            Object previous = original;
            if (reorder) {
                h.startOne(launch("Middle"), original);
                previous = h.record("Middle"); h.acknowledge("activityPaused", original);
                h.acknowledge("activityResumed", previous);
            }
            int[] completed = {0};
            Runnable finished = () -> completed[0]++;
            // Explicit admitted-account-chooser boundary; no authenticator APK or
            // chooser UI is simulated. Ordinary Activity requests cannot set this scope.
            ThreadLocal<Runnable> scope = (ThreadLocal<Runnable>)get(h.tasks, "mAccountCompletion");
            scope.set(finished);
            try {
                check(h.startOne(launch("Single").addFlags(reorder ? Intent.FLAG_ACTIVITY_REORDER_TO_FRONT : 0),
                        previous) == ActivityManager.START_SUCCESS,
                        "Authenticator launch reused an Activity without its own completion");
            } finally { scope.remove(); }
            Object fresh = h.records().get(h.records().size() - 1);
            check(fresh != original && live(h, original) && get(original, "accountCompletion") == null
                    && get(fresh, "accountCompletion") == finished
                    && h.thread.items(NewIntentItem.class, original) == 0 && completed[0] == 0,
                    "Task reuse/reorder transferred the authenticator completion to an unrelated Activity");
            h.acknowledge("activityPaused", previous);
            check(h.thread.launches(fresh) == 1 && h.thread.launches(original) == 1,
                    "Authenticator request did not launch its fresh Activity exactly once");
            h.acknowledge("activityResumed", fresh);
            h.finish(fresh);
            check(completed[0] == 1 && live(h, original),
                    "Finishing the fresh authenticator Activity lost or duplicated its completion");
        }
    }

    private static void visibilityAndRemoval() throws Exception {
        Harness h = new Harness();
        h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"), launch("Top"));
        Object root = h.record("Root"), middle = h.record("Middle"), top = h.record("Top");
        h.acknowledge("activityResumed", top);
        h.asApp(() -> check(h.api.getActivityClientController().convertToTranslucent(
                (IBinder)get(top, "token"), null), "Translucent conversion rejected"));
        check(h.thread.launches(middle) == 1 && h.thread.launches(root) == 0
                && h.thread.items(PauseActivityItem.class, middle) == 1
                && h.thread.items(ResumeActivityItem.class, middle) == 0,
                "Newly visible history should be created paused beneath the translucent top");
        Path directory = Files.createTempDirectory("task-usage");
        Path file = directory.resolve("activity-usage.bin");
        AutoCloseable usageHistory = null;
        try {
            Method callers = h.am.getClass().getDeclaredMethod("callers");
            callers.setAccessible(true);
            Class<?> usageType = type("DesktopUsageStatsService");
            IUsageStatsManager usage = (IUsageStatsManager) make(usageType,
                    new Class<?>[]{h.packages.getClass(), callers.getReturnType(), Path.class,
                            LongSupplier.class},
                    h.packages, callers.invoke(h.am), file, (LongSupplier) () -> 100L);
            usageHistory = (AutoCloseable) get(usage, "mHistory");
            Method setUsage = h.tasks.getClass().getDeclaredMethod("setUsageStats", usageType);
            setUsage.setAccessible(true);
            setUsage.invoke(h.tasks, usage);
            h.asApp(() -> {
                h.api.getActivityClientController().activityPaused((IBinder)get(middle, "token"));
                UsageEvents events = usage.queryEventsForPackage(100, 101, PKG);
                UsageEvents.Event event = new UsageEvents.Event();
                check(events.getNextEvent(event) && event.getEventType() == UsageEvents.Event.ACTIVITY_PAUSED
                        && (PKG + ".Middle").equals(event.getClassName()) && !events.hasNextEvent(),
                        "Pause-only launch did not record one real PAUSED event");
            });
        } finally {
            set(h.tasks, "mUsageStats", null);
            if (usageHistory != null) usageHistory.close();
            Files.deleteIfExists(file);
            Files.delete(directory);
        }
        h.finish(top);
        check(h.thread.launches(middle) == 1 && h.thread.items(ResumeActivityItem.class, middle) == 1,
                "Back recreated/resumed a visible parent more than once");
        Harness removal = new Harness();
        removal.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"), launch("Top"));
        Object removedTop = removal.record("Top");
        removal.acknowledge("activityResumed", removedTop);
        final boolean[] paused = {false};
        removal.thread.onSchedule = () -> {
            if (paused[0]) return;
            try {
                if (!"PAUSING".equals(removal.state(removedTop))) return;
                paused[0] = true;
                removal.acknowledge("activityPaused", removedTop);
            } catch (Exception failure) { throw new AssertionError(failure); }
        };
        check(removal.api.removeTask((Integer)get(removedTop, "taskId")), "Task removal rejected");
        check(paused[0] && removal.thread.launches(null) == 1
                && removal.records().stream().allMatch(record -> {
                    try { return (Boolean)get(record, "finishing"); }
                    catch (Exception failure) { throw new AssertionError(failure); }
                }), "Task removal instantiated history during synchronous pause reentry");
    }

    private static IAppTask appTask(IBinder target) {
        if (!realBinder) return IAppTask.Stub.asInterface(target);
        IBinder transport = new Binder() {
            @Override public IInterface queryLocalInterface(String descriptor) { return null; }
            @Override protected boolean onTransact(int code, Parcel request, Parcel reply, int flags)
                    throws RemoteException {
                return target.transact(code, request, reply, flags);
            }
        };
        return IAppTask.Stub.asInterface(transport);
    }

    private static boolean live(Harness h, Object activity) throws Exception {
        return h.records().contains(activity) && !(Boolean)get(activity, "finishing")
                && !"DESTROYED".equals(h.state(activity));
    }

    /** Android 16 ActivityStarter's complete explicit-inTask path, including flag precedence. */
    private static void appTaskLaunchFlags() throws Exception {
        int newTask = Intent.FLAG_ACTIVITY_NEW_TASK;
        int document = Intent.FLAG_ACTIVITY_NEW_DOCUMENT;
        int clearTop = Intent.FLAG_ACTIVITY_CLEAR_TOP;
        int reorder = Intent.FLAG_ACTIVITY_REORDER_TO_FRONT;
        record LaunchCase(String name, Intent intent, int count, String top,
                boolean rootSurvives, boolean middleSurvives) {}
        List<LaunchCase> cases = List.of(
                new LaunchCase("different NEW_TASK", launch("Other").addFlags(newTask), 3, "Other", true, true),
                new LaunchCase("different document", launch("Other").addFlags(newTask | document), 3, "Other", true, true),
                new LaunchCase("ordinary root", launch("Root"), 3, "Root", true, true),
                new LaunchCase("ordinary reorder", launch("Root").addFlags(reorder), 3, "Root", true, true),
                new LaunchCase("same top", launch("Middle").addFlags(newTask | Intent.FLAG_ACTIVITY_SINGLE_TOP),
                        2, "Middle", true, true),
                new LaunchCase("root NEW_TASK", launch("Root").addFlags(newTask), 2, "Middle", true, true),
                new LaunchCase("changed root intent", launch("Root").setAction(PKG + ".Changed").addFlags(newTask),
                        2, "Middle", true, true),
                new LaunchCase("clear task", launch("Root").addFlags(newTask | Intent.FLAG_ACTIVITY_CLEAR_TASK),
                        1, "Root", false, false),
                new LaunchCase("standard clear top", launch("Root").addFlags(clearTop), 1, "Root", false, false),
                new LaunchCase("reorder existing", launch("Root").addFlags(newTask | reorder), 2, "Root", true, true),
                new LaunchCase("document root", launch("Root").addFlags(document), 1, "Root", true, false),
                new LaunchCase("single top clear", launch("Root").addFlags(clearTop | Intent.FLAG_ACTIVITY_SINGLE_TOP),
                        1, "Root", true, false));
        for (LaunchCase test : cases) {
            Harness h = new Harness();
            h.start(launch("Root").addFlags(newTask).putExtra("taskBase", "original"), launch("Middle"));
            Object root = h.record("Root"), middle = h.record("Middle");
            h.acknowledge("activityResumed", middle);
            h.asApp(() -> {
                IAppTask task = appTask(h.api.getAppTasks(PKG).get(0));
                ActivityManager.RecentTaskInfo before = task.getTaskInfo();
                check(task.startActivity(h.thread.asBinder(), PKG, null, test.intent, null, null) >= 0,
                        test.name + ": start rejected");
                ActivityManager.RecentTaskInfo after = task.getTaskInfo();
                check(after.numActivities == test.count
                                && after.topActivity.equals(launch(test.top).getComponent()),
                        test.name + ": wrong live stack");
                check(after.taskId == before.taskId && after.token.equals(before.token),
                        test.name + ": task identity changed");
                check("original".equals(after.baseIntent.getStringExtra("taskBase")),
                        test.name + ": original task identity was replaced");
                check(live(h, root) == test.rootSurvives && live(h, middle) == test.middleSurvives,
                        test.name + ": wrong existing activities retired");
                if (!test.rootSurvives) {
                    Object fresh = h.record("Root");
                    check(fresh != root && h.thread.launches(fresh) == 0
                                    && h.thread.items(PauseActivityItem.class, middle) == 1,
                            test.name + ": replacement bypassed or duplicated finishing pause");
                    h.acknowledge("activityPaused", middle);
                    check(h.thread.launches(fresh) == 1, test.name + ": replacement never launched");
                }
                if (test.count == 2 && test.top.equals("Middle")) {
                    check(h.thread.items(NewIntentItem.class, middle) == (test.name.equals("same top") ? 1 : 0),
                            test.name + ": wrong new-intent delivery");
                }
            });
        }

        for (String target : List.of("Single", "Instance")) {
            for (boolean sameRoot : new boolean[]{false, true}) {
                Harness h = new Harness();
                String rootName = sameRoot ? target : "Root";
                h.start(launch(rootName).addFlags(newTask));
                Object root = h.record(rootName);
                h.asApp(() -> {
                    IAppTask task = appTask(h.api.getAppTasks(PKG).get(0));
                    rejects(IllegalArgumentException.class, () -> task.startActivity(h.thread.asBinder(),
                            PKG, null, launch(target), null, null));
                    check(task.getTaskInfo().numActivities == 1 && live(h, root)
                                    && h.thread.launches(null) == 1,
                            target + ": invalid explicit-task launch mutated its task");
                });
            }
        }

        Harness manifest = new Harness();
        manifest.start(launch("Doc").addFlags(newTask), launch("Middle"));
        Object doc = manifest.record("Doc"), middle = manifest.record("Middle");
        manifest.acknowledge("activityResumed", middle);
        manifest.asApp(() -> {
            IAppTask task = appTask(manifest.api.getAppTasks(PKG).get(0));
            task.startActivity(manifest.thread.asBinder(), PKG, null, launch("Doc"), null, null);
            check(task.getTaskInfo().numActivities == 1 && live(manifest, doc) && !live(manifest, middle),
                    "Manifest document mode did not retain its destination and clear above");
        });
        for (String name : List.of("DocNever", "DocAlways")) {
            Harness h = new Harness();
            h.start(launch("Root").addFlags(newTask));
            h.asApp(() -> {
                IAppTask task = appTask(h.api.getAppTasks(PKG).get(0));
                task.startActivity(h.thread.asBinder(), PKG, null,
                        launch(name).addFlags(document | Intent.FLAG_ACTIVITY_MULTIPLE_TASK), null, null);
                int flags = ((Intent)get(h.record(name), "intent")).getFlags();
                int expected = name.equals("DocNever") ? 0 : newTask | document | Intent.FLAG_ACTIVITY_MULTIPLE_TASK;
                check(flags == expected && task.getTaskInfo().numActivities == 2,
                        name + ": manifest document flags were not normalized in the explicit task");
            });
        }
        Harness crossPackage = new Harness();
        crossPackage.start(launch("Root").addFlags(newTask), launch("Middle"));
        crossPackage.asApp(() -> {
            IAppTask task = appTask(crossPackage.api.getAppTasks(PKG).get(0));
            ActivityManager.RecentTaskInfo before = task.getTaskInfo();
            task.startActivity(crossPackage.thread.asBinder(), PKG, null, launch(PKG + ".second", "Root")
                    .addFlags(newTask | Intent.FLAG_ACTIVITY_CLEAR_TASK), null, null);
            ActivityManager.RecentTaskInfo after = task.getTaskInfo();
            check(after != null && after.numActivities == 1 && after.token.equals(before.token)
                            && after.baseIntent.filterEquals(before.baseIntent)
                            && crossPackage.api.getAppTasks(PKG).size() == 1,
                    "Explicit-task replacement transferred the retained AppTask owner or capability");
            task.finishAndRemoveTask();
            rejects(IllegalArgumentException.class, () -> task.getTaskInfo());
        });
    }

    /** Reusing an AppTask must restore its actual lifecycle, including an unfinished pause. */
    private static void appTaskForeground() throws Exception {
        for (boolean pendingPause : new boolean[]{false, true}) {
            for (boolean singleTop : new boolean[]{false, true}) {
                Harness h = new Harness();
                h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"));
                Object middle = h.record("Middle");
                h.acknowledge("activityResumed", middle);
                int resumes = h.thread.items(ResumeActivityItem.class, middle);
                h.asApp(() -> {
                    IAppTask task = appTask(h.api.getAppTasks(PKG).get(0));
                    check(h.api.getActivityClientController().moveActivityTaskToBack((IBinder)get(middle, "token"), true),
                            "AppTask foreground setup did not hide task");
                    if (!pendingPause) {
                        h.acknowledge("activityPaused", middle);
                        h.acknowledgeStopped(middle);
                        check("STOPPED".equals(h.state(middle)), "Background task did not stop");
                    }
                    Intent intent = launch(singleTop ? "Middle" : "Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    if (singleTop) intent.addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
                    task.startActivity(h.thread.asBinder(), PKG, null, intent, null, null);
                    if (pendingPause) {
                        check("PAUSING".equals(h.state(middle)), "Restore skipped the pending pause acknowledgement");
                        h.acknowledge("activityPaused", middle);
                    }
                    check("RESUMING".equals(h.state(middle)) && h.thread.items(ResumeActivityItem.class, middle) == resumes + 1,
                            "AppTask reuse changed recency without resuming its stopped top");
                    check(task.getTaskInfo().numActivities == 2 && h.thread.launches(null) == 1
                                    && h.thread.items(NewIntentItem.class, middle) == (singleTop ? 1 : 0),
                            "Foreground restore duplicated activities or delivered an unrelated Intent");
                    h.acknowledge("activityResumed", middle);
                    check(task.getTaskInfo().isVisible && task.getTaskInfo().isFocused,
                            "Restored AppTask did not become visible and focused");
                });
            }
        }

        Harness h = new Harness();
        h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        Object root = h.record("Root");
        h.acknowledge("activityResumed", root);
        h.asApp(() -> {
            IAppTask task = appTask(h.api.getAppTasks(PKG).get(0));
            task.startActivity(h.thread.asBinder(), PKG, null, launch("Root").addFlags(
                    Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP), null, null);
            check(task.getTaskInfo().numActivities == 1 && h.thread.items(NewIntentItem.class, root) == 0,
                    "Explicit matching-root reuse incorrectly delivered a new Intent");
            task.startActivity(h.thread.asBinder(), PKG, null, launch("Middle"), null, null);
            h.acknowledge("activityPaused", root);
            Object middle = h.record("Middle");
            h.acknowledge("activityResumed", middle);
            h.acknowledgeStopped(root);
            int resumes = h.thread.items(ResumeActivityItem.class, root);
            task.startActivity(h.thread.asBinder(), PKG, null, launch("Root").addFlags(
                    Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT), null, null);
            check("PAUSING".equals(h.state(middle)) && "STOPPED".equals(h.state(root))
                            && h.thread.items(NewIntentItem.class, root) == 1 && h.thread.launches(root) == 1,
                    "Reordered live activity skipped the in-task pause handoff or launched twice");
            h.acknowledge("activityPaused", middle);
            check("RESUMING".equals(h.state(root)) && h.thread.items(ResumeActivityItem.class, root) == resumes + 1,
                    "Reordered activity did not resume after its predecessor paused");
            h.acknowledge("activityResumed", root);
            // The stable task identity survives even when its original root has finished.
            check(h.api.getActivityClientController().finishActivity((IBinder)get(root, "token"), 0, null, 0),
                    "Could not finish reordered root");
            h.acknowledge("activityPaused", root);
            int launches = h.thread.launches(null);
            task.startActivity(h.thread.asBinder(), PKG, null, launch("Root").setAction(PKG + ".Changed")
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null, null);
            check(task.getTaskInfo().numActivities == 1 && task.getTaskInfo().topActivity.equals(launch("Middle").getComponent())
                            && h.thread.launches(null) == launches,
                    "Explicit-task matching used the current bottom instead of original task identity");
        });
    }

    /** A delayed pause acknowledgement must not resume an obsolete reorder destination. */
    private static void appTaskObsoleteForeground() throws Exception {
        for (boolean hidden : new boolean[]{false, true}) {
            Harness h = new Harness();
            h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            Object root = h.record("Root");
            h.acknowledge("activityResumed", root);
            h.asApp(() -> {
                IAppTask task = appTask(h.api.getAppTasks(PKG).get(0));
                task.startActivity(h.thread.asBinder(), PKG, null, launch("Middle"), null, null);
                h.acknowledge("activityPaused", root);
                Object middle = h.record("Middle");
                h.acknowledge("activityResumed", middle);
                h.acknowledgeStopped(root);
                int resumes = h.thread.items(ResumeActivityItem.class, root);
                task.startActivity(h.thread.asBinder(), PKG, null, launch("Root").addFlags(
                        Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT), null, null);
                check("STOPPED".equals(h.state(root)) && "PAUSING".equals(h.state(middle))
                                && get(root, "waitingFor") == middle && (Boolean)get(root, "resumeAfterPause"),
                        "Obsolete-handoff setup did not wait for the previous top to pause");
                Object other;
                if (hidden) {
                    other = null;
                    check(h.api.getActivityClientController().moveActivityTaskToBack((IBinder)get(root, "token"), true),
                            "Could not hide task during reorder handoff");
                } else {
                    task.startActivity(h.thread.asBinder(), PKG, null, launch("Other"), null, null);
                    other = h.record("Other");
                }
                h.acknowledge("activityPaused", middle);
                check(h.thread.items(ResumeActivityItem.class, root) == resumes
                                && "STOPPED".equals(h.state(root)),
                        "Delayed pause resumed a " + (hidden ? "hidden" : "covered") + " reorder destination");
                check(get(root, "waitingFor") == null && !(Boolean)get(root, "resumeAfterPause"),
                        "Obsolete handoff retained pending resume work");
                h.acknowledge("activityPaused", middle);
                check(h.thread.items(ResumeActivityItem.class, root) == resumes,
                        "Duplicate acknowledgement revived an obsolete handoff");
                if (hidden) {
                    check(!task.getTaskInfo().isVisible, "Hidden task became visible on stale acknowledgement");
                    task.moveToFront(h.thread, PKG);
                } else {
                    check(task.getTaskInfo().topActivity.equals(launch("Other").getComponent())
                                    && h.thread.launches(other) == 1
                                    && h.thread.items(ResumeActivityItem.class, other) == 1,
                            "Discarding obsolete resume lost or duplicated the actual new top");
                    h.acknowledge("activityResumed", other);
                    h.finish(other);
                }
                check("RESUMING".equals(h.state(root))
                                && h.thread.items(ResumeActivityItem.class, root) == resumes + 1,
                        "Discarded handoff prevented a later legitimate foreground resume");
            });
        }
    }

    /** New explicit-task branches retain admission checks and grant ownership. */
    private static void appTaskLaunchAdmission() throws Exception {
        for (String retirement : List.of("task", "owner", "caller", "target")) {
            Harness h = new Harness();
            h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"));
            Object root = h.record("Root"), middle = h.record("Middle");
            IAppTask task = appTask(h.api.getAppTasks(PKG).get(0));
            String target = retirement.equals("target") ? PKG + ".second" : PKG;
            set(h.tasks, "mBeforeActivityPublication", (Runnable) () -> {
                try {
                    switch (retirement) {
                        case "task" -> task.finishAndRemoveTask();
                        case "owner" -> publishFixtureCode(h, PKG, code(PKG, UID));
                        case "caller" -> set(h.process, "exiting", true);
                        case "target" -> publishFixtureCode(h, target, code(target, UID + 1));
                    }
                } catch (Exception failure) { throw new AssertionError(failure); }
            });
            h.asApp(() -> check(task.startActivity(h.thread.asBinder(), PKG, null,
                    launch(target, "Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null, null)
                    == ActivityManager.START_CANCELED, retirement + " retirement did not cancel AppTask launch"));
            check(h.thread.launches(null) == 1 && h.records().stream().allMatch(r -> r == root || r == middle),
                    retirement + " retirement published replacement work");
        }

        Harness h = new Harness();
        String creator = PKG + ".second";
        android.net.Uri uri = android.net.Uri.parse("content://" + creator + ".grants/app-task");
        startFromCreator(h, creator, () -> true, launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                launch("Middle").setData(uri).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION));
        Object root = h.record("Root"), middle = h.record("Middle");
        h.acknowledge("activityResumed", middle);
        Method service = h.tasks.getClass().getDeclaredMethod("uriGrants"); service.setAccessible(true);
        Object grants = service.invoke(h.tasks);
        java.util.Map<?, ?> owned = (java.util.Map<?, ?>)get(grants, "mOwned");
        h.asApp(() -> {
            IAppTask task = appTask(h.api.getAppTasks(PKG).get(0));
            rejects(SecurityException.class, () -> task.startActivity(new Binder(), PKG, null,
                    launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null, null));
            rejects(SecurityException.class, () -> task.startActivity(h.thread.asBinder(), creator, null,
                    launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null, null));
            for (String target : List.of("Private", "Guarded")) {
                rejects(SecurityException.class, () -> task.startActivity(h.thread.asBinder(), PKG, null,
                        launch(creator, target).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null, null));
            }
            Intent invalidUri = launch("Root").setData(android.net.Uri.parse("content://1@" + creator + ".grants/denied"))
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
                            | Intent.FLAG_GRANT_READ_URI_PERMISSION);
            rejects(SecurityException.class, () -> task.startActivity(h.thread.asBinder(), PKG, null, invalidUri, null, null));
            check(task.getTaskInfo().numActivities == 2 && h.records().get(1) == middle
                            && grantCount(grants) == 1 && owned.size() == 1
                            && owned.containsKey(get(middle, "token")),
                    "Rejected AppTask request changed history, order or grants");
            task.startActivity(h.thread.asBinder(), PKG, null, launch("Root").setData(uri).addFlags(
                    Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
                            | Intent.FLAG_GRANT_READ_URI_PERMISSION), null, null);
            check(grantCount(grants) == 1 && owned.size() == 2
                            && owned.containsKey(get(root, "token")) && owned.containsKey(get(middle, "token")),
                    "AppTask reorder did not assign the grant to its reused activity");
            h.acknowledge("activityPaused", middle);
            h.acknowledge("activityResumed", root);
            h.finish(root); h.acknowledge("activityDestroyed", root);
            check(grantCount(grants) == 1 && owned.size() == 1 && owned.containsKey(get(middle, "token")),
                    "AppTask reused owner leaked its grant or revoked another activity's grant");
        });
    }

    @SuppressWarnings("unchecked")
    private static void appTaskRecents() throws Exception {
        Harness h = new Harness();
        CountDownLatch changed = new CountDownLatch(1);
        TaskStackListener listener = new TaskStackListener() {
            @Override public void onTaskStackChanged() { changed.countDown(); }
        };
        h.asApp(() -> rejects(SecurityException.class, () -> h.api.registerTaskStackListener(listener)));
        h.api.registerTaskStackListener(listener);

        Intent root = launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK).putExtra("base", "original");
        check(h.start(root, launch("Middle")) == ActivityManager.START_SUCCESS, "first AppTask launch");
        check(changed.await(5, TimeUnit.SECONDS), "task listener missed publication");
        h.api.unregisterTaskStackListener(listener);
        Object middle = h.record("Middle");
        h.acknowledge("activityResumed", middle);
        int rootId = (Integer) get(middle, "taskId");
        check(h.start(launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK))
                == ActivityManager.START_SUCCESS, "second AppTask launch");

        String second = PKG + ".second";
        check(h.api.startActivity(null, second, null, launch(second, "Root"), null,
                null, null, -1, 0, null, null) == ActivityManager.START_SUCCESS, "foreign task launched");
        check(h.api.getRecentTasks(10, 0, 0).getList().size() == 3, "system Recents lost tasks");
        IAppTask[] retained = new IAppTask[1];
        h.asApp(() -> {
            List<IBinder> owned = h.api.getAppTasks(PKG);
            check(owned.size() == 2, "AppTasks leaked another package");
            check(appTask(owned.get(0)).getTaskInfo().taskId != rootId, "most recent AppTask first");
            IAppTask task = retained[0] = appTask(owned.get(1));
            ActivityManager.RecentTaskInfo first = task.getTaskInfo();
            check(first.id == rootId && first.persistentId == rootId && first.numActivities == 2,
                    "AppTask snapshot has unsteady identity or incomplete members");
            check(first.topActivity.getClassName().endsWith(".Middle")
                            && "original".equals(first.baseIntent.getStringExtra("base")),
                    "AppTask lost the original base Intent");
            first.baseIntent.putExtra("base", "mutation");
            check("original".equals(task.getTaskInfo().baseIntent.getStringExtra("base")),
                    "AppTask snapshot aliases the server Intent");
            List<ActivityManager.RecentTaskInfo> recent = h.api.getRecentTasks(10, 0, 0).getList();
            check(recent.size() == 2 && recent.get(1).baseIntent.getExtras() == null,
                    "public Recents leaks foreign tasks or Intent extras");
            check(h.api.getRecentTasks(1, 0, 0).getList().size() == 1, "Recents limit not applied");
            rejects(SecurityException.class, () -> h.api.getAppTasks(second));
            rejects(SecurityException.class, () -> h.api.getRecentTasks(10, 0, 10));

            check(h.api.getActivityClientController().moveActivityTaskToBack((IBinder)get(middle, "token"), true),
                    "could not move AppTask to the back");
            task.setExcludeFromRecents(true);
            check(h.api.getRecentTasks(10, 0, 0).getList().size() == 1, "excluded background task visible");
            check(h.api.getRecentTasks(10, ActivityManager.RECENT_WITH_EXCLUDED, 0).getList().size() == 2,
                    "RECENT_WITH_EXCLUDED failed");
            check(h.api.getAppTasks(PKG).size() == 2, "excluded task lost its AppTask capability");
            task.setExcludeFromRecents(false);
            check(h.api.getRecentTasks(10, 0, 0).getList().size() == 2, "un-excluding did not restore task");
            task.moveToFront(h.thread, PKG);
            check(appTask(h.api.getAppTasks(PKG).get(0)).getTaskInfo().taskId == rootId,
                    "AppTask.moveToFront did not update recency");
            check(task.startActivity(h.thread.asBinder(), PKG, null, launch(second, "Middle"), null, null)
                    == ActivityManager.START_SUCCESS, "AppTask.startActivity rejected exported target");
            ActivityManager.RecentTaskInfo mixed = task.getTaskInfo();
            check(mixed.numActivities == 3 && mixed.topActivity.getPackageName().isEmpty()
                            && mixed.topActivityInfo == null && mixed.token.equals(first.token),
                    "mixed-package snapshot exposed another app or replaced the task token");
            check(((Integer)get(h.record(second, "Middle"), "taskId")) == rootId,
                    "AppTask.startActivity created an unrelated task");
            Bundle[] result = new Bundle[1];
            task.requestWindowingLayer(0, new IRemoteCallback.Stub() {
                @Override public void sendResult(Bundle reply) { result[0] = reply; }
            });
            check(result[0].getInt(TaskWindowingLayerRequestHandler.REMOTE_CALLBACK_RESULT_KEY)
                    == TaskWindowingLayerRequestHandler.RESULT_FAILED_BAD_STATE,
                    "unavailable windowing-layer transition never completed");
        });

        Class<?> processType = h.process.getClass();
        long previous = Binder.clearCallingIdentity();
        try {
            // An attached caller may not operate another package's AppTask
            // through a passed binder.
            int foreignPid = PID + 100;
            Binder.restoreCallingIdentity(((long) (UID + 1) << 32) | foreignPid);
            Object otherProcess = make(processType, new Class<?>[]{h.tasks.getClass(), int.class,
                    IApplicationThread.class}, h.tasks, foreignPid, new AppThread());
            set(otherProcess, "packageName", second);
            set(otherProcess, "processName", second);
            set(otherProcess, "ready", true);
            ((List<Object>) get(h.tasks, "mProcesses")).add(otherProcess);
            rejects(SecurityException.class, () -> retained[0].getTaskInfo());
            rejects(SecurityException.class, () -> retained[0].finishAndRemoveTask());
            check(h.api.getRecentTasks(10, 0, 0).getList().size() == 1, "foreign app sees unrelated Recents");
        } finally { Binder.restoreCallingIdentity(previous); }

        h.asApp(() -> {
            IAppTask task = retained[0];
            task.finishAndRemoveTask();
            rejects(IllegalArgumentException.class, () -> task.getTaskInfo());
            check(h.api.getAppTasks(PKG).size() == 1, "removed task remains accessible through a live handle");
            rejects(IllegalArgumentException.class, () -> task.setExcludeFromRecents(true));
            rejects(IllegalArgumentException.class, () -> task.startActivity(h.thread.asBinder(), PKG,
                    null, launch("Top"), null, null));
        });

        Harness died = new Harness();
        died.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        Object record = died.record("Root");
        set(record, "savedState", new Bundle());
        IAppTask handle = appTask(died.api.getAppTasks(PKG).get(0));
        ActivityManager.RecentTaskInfo beforeDeath = handle.getTaskInfo();
        Method death = died.tasks.getClass().getDeclaredMethod("processDied", died.process.getClass());
        death.setAccessible(true);
        death.invoke(died.tasks, died.process);
        ActivityManager.RecentTaskInfo afterDeath = handle.getTaskInfo();
        check(afterDeath != null && afterDeath.taskId == beforeDeath.taskId
                        && afterDeath.token.equals(beforeDeath.token) && !afterDeath.isVisible,
                "process death retired the AppTask instead of preserving saved history");

        Harness cleared = new Harness();
        cleared.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"));
        IAppTask clearedTask = appTask(cleared.api.getAppTasks(PKG).get(0));
        ActivityManager.RecentTaskInfo original = clearedTask.getTaskInfo();
        cleared.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK)
                .putExtra("base", "replacement"));
        ActivityManager.RecentTaskInfo renewed = clearedTask.getTaskInfo();
        check(renewed != null && renewed.taskId == original.taskId && renewed.token.equals(original.token)
                        && renewed.numActivities == 1 && "replacement".equals(renewed.baseIntent.getStringExtra("base")),
                "CLEAR_TASK did not reset metadata while retaining the task identity");

        Harness race = new Harness();
        race.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        IAppTask racingHandle = appTask(race.api.getAppTasks(PKG).get(0));
        set(race.tasks, "mBeforeActivityPublication", (Runnable) () -> {
            try { racingHandle.finishAndRemoveTask(); }
            catch (RemoteException e) { throw new AssertionError(e); }
        });
        race.asApp(() -> {
            check(racingHandle.startActivity(race.thread.asBinder(), PKG, null,
                    launch("Middle"), null, null) == ActivityManager.START_CANCELED,
                    "a removed AppTask silently published a new task");
            check(race.api.getAppTasks(PKG).isEmpty(), "task launch race published replacement work");
        });
    }

    private static void attachAndReentry() throws Exception {
        Harness h = new Harness();
        set(h.process, "ready", false);
        h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"), launch("Top"));
        check(h.thread.transactions.isEmpty() && get(h.record("Root"), "app") == null, "Cold parents launched");
        Method attached = h.tasks.getClass().getDeclaredMethod("finishAttachApplication", int.class);
        attached.setAccessible(true); attached.invoke(h.tasks, PID);
        check(h.thread.launches(null) == 1 && h.thread.launches(h.record("Top")) == 1,
                "Attachment instantiated deferred parents");
        Harness reentrant = new Harness();
        final boolean[] called = {false};
        reentrant.thread.onSchedule = () -> {
            if (called[0]) return;
            called[0] = true;
            try {
                check(reentrant.records().size() == 3 && reentrant.thread.launches(reentrant.record("Root")) == 0,
                        "Callback observed an incomplete/eager stack");
                reentrant.acknowledge("activityResumed", reentrant.record("Top"));
                reentrant.start(launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK));
            } catch (Exception failure) { throw new AssertionError(failure); }
        };
        reentrant.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"), launch("Top"));
        check(called[0] && "RESUMED".equals(reentrant.state(reentrant.record("Top"))), "Synchronous callback corrupted stack");
        check(!get(reentrant.record("Other"), "taskId").equals(get(reentrant.record("Root"), "taskId"))
                && reentrant.thread.launches(reentrant.record("Other")) == 1,
                "A reentrant launch inherited another batch's task/publication scope");
        Harness many = new Harness();
        Intent[] stack = new Intent[64];
        for (int i = 0; i < stack.length; i++) stack[i] = launch(i == stack.length - 1 ? "Top" : "Root");
        stack[0].addFlags(Intent.FLAG_ACTIVITY_NEW_TASK); many.start(stack);
        check(many.records().size() == stack.length && many.thread.launches(null) == 1
                && ((List<?>)get(many.process, "activities")).size() == 1,
                "Deep history allocated one live Activity per parent");
        Harness death = new Harness();
        death.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"), launch("Top"));
        Object next = death.record("Middle"), bottom = death.record("Root");
        Method died = death.tasks.getClass().getDeclaredMethod("processDied", death.process.getClass());
        died.setAccessible(true); died.invoke(death.tasks, death.process);
        check(death.records().size() == 2 && !(Boolean)get(next, "deferredHistory")
                && get(next, "app") == null && (Boolean)get(bottom, "deferredHistory"),
                "Foreground process death stranded or eagerly instantiated the retained history");
        Harness failure = new Harness();
        failure.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"), launch("Top"));
        Class<?> starter = type("ActivityTaskManagerService$ProcessStarter");
        java.util.concurrent.atomic.AtomicInteger starts = new java.util.concurrent.atomic.AtomicInteger();
        set(failure.tasks, "mStarter", java.lang.reflect.Proxy.newProxyInstance(starter.getClassLoader(),
                new Class<?>[]{starter}, (proxy, method, args) -> { starts.incrementAndGet(); return 0; }));
        died.invoke(failure.tasks, failure.process);
        check(starts.get() == 2 && failure.records().isEmpty()
                && ((java.util.Map<?, ?>)get(failure.tasks, "mStarting")).isEmpty()
                && ((List<?>)get(failure.tasks, "mTaskOrder")).isEmpty(),
                "Failed history activation retained records/tasks or retried the same activity");
    }

    private static void permissions() throws Exception {
        Harness h = new Harness();
        rejects(SecurityException.class, () -> h.start(launch(PKG + ".second", "Private")));
        check(h.records().isEmpty(), "Unexported target was published");
        rejects(SecurityException.class, () -> h.start(launch(PKG + ".second", "Guarded")));
        check(h.records().isEmpty(), "Permission-protected target was published without its permission");
        rejects(SecurityException.class, () -> h.asApp(() -> h.api.startActivities(h.thread,
                PKG + ".second", null, new Intent[]{launch("Root")}, new String[1], null, null, 0)));
        check(h.records().isEmpty(), "Caller package spoofing published history");
    }

    /** Real policy/controller and ATM; only the human dialog and OS process boundary are queued. */
    private static final class ReviewFixture {
        static final String CAMERA = "android.permission.CAMERA";
        // Each fixture is a distinct installed UID; ART persists earlier reviews.
        static final java.util.concurrent.atomic.AtomicInteger NEXT_UID =
                new java.util.concurrent.atomic.AtomicInteger(UID + 30);
        final Harness h;
        final ApkPackage target;
        final PermissionPolicy policy;
        final AppThread targetThread = new AppThread();
        final java.util.concurrent.BlockingQueue<Runnable> queue = new java.util.concurrent.LinkedBlockingQueue<>();
        final CountDownLatch queued = new CountDownLatch(1);
        int choice = 2, prompts;
        @SuppressWarnings("unchecked")
        ReviewFixture(String name) throws Exception { this(new Harness(), name); }
        @SuppressWarnings("unchecked")
        ReviewFixture(Harness harness, String name) throws Exception {
            h = harness;
            policy = ((PackageManagerService)h.packages).permissions();
            if (!realBinder) {
                // The host has no framework-res.apk. This definition is the CAMERA
                // permission from android-16.0.0_r4; Windows reads its real manifest.
                Object catalog = get(policy, "mCatalog");
                android.content.pm.PermissionInfo camera = new android.content.pm.PermissionInfo(
                        "android.permission.BACKGROUND_CAMERA");
                camera.name = CAMERA; camera.packageName = "android";
                camera.protectionLevel = android.content.pm.PermissionInfo.PROTECTION_DANGEROUS
                        | android.content.pm.PermissionInfo.PROTECTION_FLAG_INSTANT;
                camera.group = "android.permission-group.UNDEFINED";
                ((java.util.Map<String, android.content.pm.PermissionInfo>)get(catalog, "mFramework"))
                        .put(CAMERA, camera);
                set(catalog, "mLoaded", true);
            }
            int targetUid = NEXT_UID.getAndIncrement();
            check(targetUid >= android.os.Process.FIRST_APPLICATION_UID
                    && targetUid <= android.os.Process.LAST_APPLICATION_UID,
                    "Review fixture exhausted application UIDs");
            target = legacyCode("fixture.taskstack.review." + name, targetUid);
            publishFixtureCode(h, target.packageName, target);
            initialize();
            check(pending(), "Fresh legacy fixture inherited a completed permission review");
            Class<?> decisionType = type("PermissionRequests$Decision");
            Object decision = java.lang.reflect.Proxy.newProxyInstance(decisionType.getClassLoader(),
                    new Class<?>[]{decisionType}, (proxy, method, args) -> {
                        if (!method.getName().equals("decideReview")) return -1;
                        check(target.packageName.equals(args[0]) && ((String[])args[1]).length == 1,
                                "Review dialog lost its captured permission groups");
                        prompts++; return choice;
                    });
            java.util.concurrent.Executor executor = task -> { queue.add(task); queued.countDown(); };
            Object requests = make(type("PermissionRequests"), new Class<?>[]{PackageManagerService.class,
                    java.util.concurrent.Executor.class, decisionType}, h.packages, executor, decision);
            set(h.tasks, "mPermissionRequests", requests);
            // An already attached test process receives real LaunchActivityItem objects;
            // no ActivityThread, native windows or APK installation are simulated.
            long identity = Binder.clearCallingIdentity();
            Object process;
            try {
                Binder.restoreCallingIdentity(((long)target.uid() << 32) | (PID + 30));
                process = make(type("ActivityTaskManagerService$ProcessRecord"), new Class<?>[]{
                        type("ActivityTaskManagerService"), int.class, IApplicationThread.class},
                        h.tasks, PID + 30, targetThread);
            } finally { Binder.restoreCallingIdentity(identity); }
            set(process, "packageName", target.packageName); set(process, "processName", target.packageName);
            set(process, "packageCode", target); set(process, "ready", true);
            ((List<Object>)get(h.tasks, "mProcesses")).add(process);
        }
        static ApkPackage legacyCode(String name, int uid) throws Exception {
            return code(name, uid, 22, true);
        }
        void initialize() throws Exception {
            Method initialize = policy.getClass().getDeclaredMethod("initializePackages");
            initialize.setAccessible(true); initialize.invoke(policy);
        }
        Intent intent() { return launch(target.packageName, "Middle"); }
        boolean pending() throws Exception {
            Method pending = policy.getClass().getDeclaredMethod("isReviewRequired", ApkPackage.class);
            pending.setAccessible(true); return (Boolean)pending.invoke(policy, target);
        }
        void choose() throws Exception {
            Runnable task = queue.poll(5, TimeUnit.SECONDS);
            check(task != null, "No pending production permission review");
            task.run();
        }
        int targetRecords() throws Exception {
            int count = 0;
            for (Object record : h.records()) {
                if (target.packageName.equals(((ActivityInfo)get(record, "info")).packageName)) count++;
            }
            return count;
        }
    }

    /** Metadata and cancellation-only assertions; no component/application entry is invoked. */
    @SuppressWarnings({"unchecked", "rawtypes"})
    private static void legacyReviewComponentGuards() throws Exception {
        ReviewFixture review = new ReviewFixture("componentguards");
        Harness h = review.h;
        PackageManagerService pm = (PackageManagerService)h.packages;
        Class<?> workType = type("ActivityTaskManagerService$PendingWork");
        Class<?> kindType = type("ApkPackage$ComponentKind");
        java.util.concurrent.atomic.AtomicInteger executed = new java.util.concurrent.atomic.AtomicInteger();
        java.util.concurrent.atomic.AtomicInteger canceled = new java.util.concurrent.atomic.AtomicInteger();
        java.util.function.Consumer<Object> work = ignored -> executed.incrementAndGet();
        List<Object> admissions = new ArrayList<>();
        String[] components = {"ReviewService", "ReviewReceiver", "GrantProvider"};
        String[] kinds = {"SERVICE", "RECEIVER", "PROVIDER"};
        Method current = workType.getDeclaredMethod("current", PackageManagerService.class);
        current.setAccessible(true);
        for (int i = 0; i < components.length; i++) {
            Object pending = make(workType, new Class<?>[]{ApkPackage.class, String.class, kindType,
                    String.class, java.util.function.Consumer.class, Runnable.class},
                    review.target, review.target.packageName + "." + components[i],
                    Enum.valueOf((Class)kindType, kinds[i]), review.target.packageName,
                    work, (Runnable)canceled::incrementAndGet);
            admissions.add(pending);
            check(!(Boolean)current.invoke(pending, pm), "Pending review admitted " + kinds[i] + " work");
        }
        List<Object> queued = (List<Object>)get(h.tasks, "mPendingWork");
        queued.addAll(admissions);
        Method cancel = h.tasks.getClass().getDeclaredMethod("cancelInvalidProcessWork", ApkPackage.class, String.class);
        cancel.setAccessible(true);
        cancel.invoke(h.tasks, review.target, review.target.packageName);
        cancel.invoke(h.tasks, review.target, review.target.packageName);
        check(queued.isEmpty() && canceled.get() == 3 && executed.get() == 0,
                "Review refusal stranded or duplicated a queued cancellation callback");

        Object services = get(h.am, "mServices"), providers = get(h.am, "mProviders"),
                broadcasts = get(h.am, "mBroadcasts");
        android.content.pm.ServiceInfo serviceInfo = new android.content.pm.ServiceInfo();
        serviceInfo.packageName = review.target.packageName;
        serviceInfo.name = review.target.packageName + ".ReviewService";
        Class<?> serviceType = type("ActiveServices$ServiceRecord");
        Object service = make(serviceType, new Class<?>[]{android.content.pm.ServiceInfo.class, ApkPackage.class},
                serviceInfo, review.target);
        Method serviceReviewed = services.getClass().getDeclaredMethod("serviceReviewed", serviceType);
        serviceReviewed.setAccessible(true);
        check(!(Boolean)serviceReviewed.invoke(services, service), "Cached service escaped the review guard");
        Class<?> bindingType = type("ActiveServices$IntentBindRecord"),
                connectionType = type("ActiveServices$ConnectionRecord");
        Intent bindingIntent = new Intent().setComponent(new ComponentName(serviceInfo.packageName, serviceInfo.name));
        Object binding = make(bindingType, new Class<?>[]{serviceType, Intent.class}, service, bindingIntent);
        java.util.concurrent.atomic.AtomicInteger bindingCanceled = new java.util.concurrent.atomic.AtomicInteger();
        android.app.IServiceConnection connection = new android.app.IServiceConnection.Default() {
            final IBinder binder = new Binder();
            @Override public IBinder asBinder() { return binder; }
            @Override public void connected(ComponentName name, IBinder published, android.app.IBinderSession session, boolean dead) {
                check(dead && published == null, "Canceled review returned a service capability");
                bindingCanceled.incrementAndGet();
            }
        };
        Object connectionRecord = make(connectionType, new Class<?>[]{bindingType, android.app.IServiceConnection.class,
                long.class, IApplicationThread.class, java.util.function.BooleanSupplier.class,
                type("ActivityTaskManagerService$ProcessRecord")}, binding, connection, (long)Context.BIND_AUTO_CREATE,
                null, (java.util.function.BooleanSupplier)() -> true, null);
        set(connectionRecord, "reviewPending", true);
        ((List<Object>)get(binding, "connections")).add(connectionRecord);
        ((java.util.Map<Object, Object>)get(service, "bindings")).put(new Intent.FilterComparison(bindingIntent), binding);
        ((java.util.Map<Object, Object>)get(services, "mServices")).put(bindingIntent.getComponent(), service);
        ((java.util.Map<Object, Object>)get(services, "mConnections")).put(connection.asBinder(),
                new ArrayList<>(List.of(connectionRecord)));
        Method cancelBinding = services.getClass().getDeclaredMethod("cancelBinding", connectionType);
        cancelBinding.setAccessible(true);
        cancelBinding.invoke(services, connectionRecord);
        cancelBinding.invoke(services, connectionRecord);
        check(bindingCanceled.get() == 1 && ((Collection<?>)get(binding, "connections")).isEmpty()
                && ((java.util.Map<?, ?>)get(services, "mConnections")).isEmpty(),
                "Canceled service review stranded a connection or completed it twice");

        android.content.pm.ProviderInfo providerInfo = new android.content.pm.ProviderInfo();
        providerInfo.packageName = review.target.packageName;
        providerInfo.name = review.target.packageName + ".GrantProvider";
        Class<?> installType = type("ContentProviders$ProviderInstall");
        Object install = make(installType, new Class<?>[]{ApkPackage.class, android.content.pm.ProviderInfo.class},
                review.target, providerInfo);
        Method installCurrent = providers.getClass().getDeclaredMethod("current", installType);
        installCurrent.setAccessible(true);
        check(!(Boolean)installCurrent.invoke(providers, install), "Provider installation/publication escaped review");

        Class<?> senderType = type("BroadcastController$Sender");
        Object sender = make(senderType, new Class<?>[]{String.class, int.class, boolean.class,
                java.util.function.BooleanSupplier.class}, "android", android.os.Process.SYSTEM_UID,
                true, (java.util.function.BooleanSupplier)() -> true);
        Class<?> receiverType = type("BroadcastController$ReceiverList"),
                filterType = type("BroadcastController$ReceiverFilter");
        Object receiver = make(receiverType, new Class<?>[]{android.content.IIntentReceiver.class,
                type("ActivityTaskManagerService$ProcessRecord"), String.class, ApkPackage.class},
                null, null, review.target.packageName, review.target);
        Object filter = make(filterType, new Class<?>[]{android.content.IntentFilter.class, String.class, int.class},
                new android.content.IntentFilter("fixture.review"), null, Context.RECEIVER_EXPORTED);
        Method registeredAllowed = broadcasts.getClass().getDeclaredMethod("registeredAllowed", senderType, receiverType, filterType);
        registeredAllowed.setAccessible(true);
        check(!(Boolean)registeredAllowed.invoke(broadcasts, sender, receiver, filter),
                "Registered receiver escaped the review guard for a trusted system sender");

        java.util.concurrent.atomic.AtomicInteger approved = new java.util.concurrent.atomic.AtomicInteger();
        java.util.concurrent.atomic.AtomicInteger declined = new java.util.concurrent.atomic.AtomicInteger();
        java.util.concurrent.atomic.AtomicBoolean lifetime = new java.util.concurrent.atomic.AtomicBoolean(true);
        Method request = h.tasks.getClass().getDeclaredMethod("requestComponentPermissionReview", ApkPackage.class,
                boolean.class, java.util.function.BooleanSupplier.class, Runnable.class, Runnable.class);
        request.setAccessible(true);
        request.invoke(h.tasks, review.target, false, (java.util.function.BooleanSupplier)lifetime::get,
                (Runnable)approved::incrementAndGet, (Runnable)declined::incrementAndGet);
        check(declined.get() == 1 && approved.get() == 0 && review.queue.isEmpty() && review.prompts == 0,
                "Background component refusal waited for review or displayed a prompt");
        request.invoke(h.tasks, review.target, true, (java.util.function.BooleanSupplier)lifetime::get,
                (Runnable)approved::incrementAndGet, (Runnable)() -> {
                    declined.incrementAndGet();
                    throw new IllegalStateException("fixture cancellation callback");
                });
        check(approved.get() == 0 && declined.get() == 1 && review.queue.size() == 1,
                "Foreground review did not defer its continuation");
        lifetime.set(false);
        review.choose();
        check(!review.pending() && approved.get() == 0 && declined.get() == 2,
                "Retired authority was resumed after a confirmed review");
        check(((Collection<?>)get(h.tasks, "mNativeUiActivities")).isEmpty(),
                "Canceled component review retained its native UI reservation");
        for (int i = 0; i < admissions.size(); i++) {
            check((Boolean)current.invoke(admissions.get(i), pm), "Completed review still blocked " + kinds[i]);
        }
        check((Boolean)serviceReviewed.invoke(services, service), "Completed review still blocked cached service admission");
        check((Boolean)installCurrent.invoke(providers, install), "Completed review still blocked provider admission");
        check((Boolean)registeredAllowed.invoke(broadcasts, sender, receiver, filter),
                "Completed review still blocked registered receiver admission");
        lifetime.set(true);
        request.invoke(h.tasks, review.target, true, (java.util.function.BooleanSupplier)lifetime::get,
                (Runnable)approved::incrementAndGet, (Runnable)declined::incrementAndGet);
        review.choose();
        check(approved.get() == 1 && declined.get() == 2 && review.queue.isEmpty() && review.prompts == 1,
                "An already completed review did not release its current continuation exactly once");
        Object rejectedProcess = null;
        for (Object process : (List<Object>)get(h.tasks, "mProcesses")) {
            if (get(process, "packageCode") == review.target) rejectedProcess = process;
        }
        check(rejectedProcess != null, "Missing process identity for queue ownership assertions");
        Method cancelProcess = h.tasks.getClass().getDeclaredMethod("cancelProcessWork", ApkPackage.class,
                String.class, type("ActivityTaskManagerService$ProcessRecord"));
        cancelProcess.setAccessible(true);
        set(admissions.get(0), "awaitingProcess", rejectedProcess);
        queued.addAll(admissions);
        cancelProcess.invoke(h.tasks, review.target, review.target.packageName, rejectedProcess);
        check(canceled.get() == 4 && queued.size() == 2 && queued.contains(admissions.get(1))
                && queued.contains(admissions.get(2)),
                "Rejecting an unbound process canceled newer unassigned work or retained its own work");
        com.gesher.server.ProcessExitStatus exits = (com.gesher.server.ProcessExitStatus)get(h.tasks, "mExitStatus");
        exits.started(review.target.packageName, 71);
        Object oldGeneration = exits.capture(review.target.packageName, 71);
        exits.started(review.target.packageName, 72);
        Object newGeneration = exits.capture(review.target.packageName, 72);
        set(rejectedProcess, "exitGeneration", oldGeneration);
        set(admissions.get(0), "awaitingProcess", null);
        set(admissions.get(0), "launchGeneration", oldGeneration);
        set(admissions.get(2), "launchGeneration", newGeneration);
        queued.add(admissions.get(0));
        cancelProcess.invoke(h.tasks, review.target, review.target.packageName, rejectedProcess);
        check(canceled.get() == 5 && queued.size() == 2 && queued.contains(admissions.get(1))
                && queued.contains(admissions.get(2)), "Process rejection crossed its captured generation");
        queued.add(admissions.get(0));
        set(admissions.get(0), "awaitingProcess", rejectedProcess);
        Method release = h.tasks.getClass().getDeclaredMethod("releaseProcessWorkLocked",
                type("ActivityTaskManagerService$ProcessRecord"));
        release.setAccessible(true);
        synchronized (h.tasks) { release.invoke(h.tasks, rejectedProcess); }
        check(get(admissions.get(0), "awaitingProcess") == null
                && get(admissions.get(0), "launchGeneration") == null
                && get(admissions.get(2), "launchGeneration") == newGeneration,
                "Normal retirement did not release only its own work for recovery");
        set(admissions.get(0), "launchGeneration", oldGeneration);
        Class<?> pendingProcessType = type("ActivityTaskManagerService$PendingProcess");
        Object pendingProcess = make(pendingProcessType, new Class<?>[]{String.class, String.class, String.class},
                review.target.packageName, review.target.packageName, "guard-unit");
        set(pendingProcess, "exitGeneration", oldGeneration);
        ((java.util.Map<Long, Object>)get(h.tasks, "mStarting")).put(71L, pendingProcess);
        Method failed = h.tasks.getClass().getDeclaredMethod("startFailed", long.class, pendingProcessType);
        failed.setAccessible(true);
        failed.invoke(h.tasks, 71L, pendingProcess);
        failed.invoke(h.tasks, 71L, pendingProcess);
        check(canceled.get() == 6 && queued.size() == 2 && queued.contains(admissions.get(1))
                && queued.contains(admissions.get(2)), "Failed process start stranded work or canceled a later generation");
        queued.clear();
        publishFixtureCode(h, review.target.packageName,
                ReviewFixture.legacyCode(review.target.packageName, review.target.uid()));
        for (Object pending : admissions) check(!(Boolean)current.invoke(pending, pm),
                "Review approval survived replacement of its target generation");
        check(!(Boolean)serviceReviewed.invoke(services, service)
                && !(Boolean)installCurrent.invoke(providers, install)
                && !(Boolean)registeredAllowed.invoke(broadcasts, sender, receiver, filter),
                "Cached component authority survived replacement of its package");
        check(executed.get() == 0 && review.targetThread.transactions.isEmpty(),
                "Guard assertions entered application code");
    }

    /** A timed call also makes the old blocking production implementation a decisive control. */
    private static void returnsBeforeConsent(ReviewFixture review, Checked launch) throws Exception {
        CountDownLatch returned = new CountDownLatch(1);
        java.util.concurrent.atomic.AtomicReference<Throwable> failure = new java.util.concurrent.atomic.AtomicReference<>();
        Thread caller = new Thread(() -> {
            try { launch.run(); } catch (Throwable problem) { failure.set(problem); }
            finally { returned.countDown(); }
        }, "fixture-legacy-review-caller");
        caller.setDaemon(true); caller.start();
        boolean reached = review.queued.await(5, TimeUnit.SECONDS);
        if (!reached && failure.get() != null) throw new AssertionError("Review admission failed", failure.get());
        check(reached, "Activity start never reached permission review");
        boolean responsive = returned.await(1, TimeUnit.SECONDS);
        if (!responsive) {
            // Unblock the negative control before reporting its actual failure.
            review.choice = 0; review.choose(); caller.join(5000);
        }
        check(responsive, "Activity start blocked its caller until human permission review completed");
        if (failure.get() != null) throw new AssertionError("Review admission failed", failure.get());
    }

    private static Object reviewSource(ReviewFixture review) throws Exception {
        Harness h = review.h;
        h.startOne(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
        Object source = h.record("Root"); h.acknowledge("activityResumed", source);
        return source;
    }

    private static List<android.app.ResultInfo> reviewResults(Harness h, Object recipient) throws Exception {
        List<android.app.ResultInfo> result = new ArrayList<>();
        IBinder token = (IBinder)get(recipient, "token");
        for (ClientTransaction transaction : h.thread.transactions) {
            for (var item : transaction.getTransactionItems()) {
                if (item instanceof ActivityResultItem delivered && delivered.getActivityToken() == token) {
                    for (Object value : (List<?>)get(delivered, "mResultInfoList")) result.add((android.app.ResultInfo)value);
                }
            }
        }
        for (Object value : (List<?>)get(recipient, "pendingResults")) result.add((android.app.ResultInfo)value);
        return result;
    }

    private static void legacyReviewSlowLaunch() throws Exception {
        ReviewFixture review = new ReviewFixture("slow");
        Harness h = review.h;
        Object source = reviewSource(review);
        Intent requested = review.intent().putExtra("review-payload", "original");
        returnsBeforeConsent(review, () -> check(h.startOne(requested, source)
                == ActivityManager.START_SUCCESS, "Review launch was not accepted"));
        requested.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK).putExtra("review-payload", "changed");
        check(review.pending() && review.targetRecords() == 0 && review.prompts == 0
                && review.targetThread.launches(null) == 0, "Target ran before user permission review");
        check("PAUSING".equals(h.state(source)) && (Integer)get(source, "nativeUiCount") == 1,
                "Review did not pause and retain its covered activity");
        h.acknowledge("activityPaused", source);
        CountDownLatch unrelated = new CountDownLatch(1);
        java.util.concurrent.atomic.AtomicReference<Throwable> failure = new java.util.concurrent.atomic.AtomicReference<>();
        Thread other = new Thread(() -> {
            try {
                h.startOne(launch("Other").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                        | Intent.FLAG_ACTIVITY_MULTIPLE_TASK), null);
                Object activity = h.record("Other"); h.acknowledge("activityResumed", activity);
                h.finish(activity);
            } catch (Throwable problem) { failure.set(problem); }
            finally { unrelated.countDown(); }
        });
        other.setDaemon(true); other.start();
        check(unrelated.await(2, TimeUnit.SECONDS), "Slow review held launch/lifecycle work for another task");
        if (failure.get() != null) throw new AssertionError("Unrelated launch/cancellation failed", failure.get());
        check(review.targetRecords() == 0 && review.queue.size() == 1,
                "Unrelated lifecycle work consumed or bypassed the review");
        review.choose();
        check(!review.pending() && review.prompts == 1 && review.targetRecords() == 1
                && review.targetThread.launches(null) == 1, "Approved target did not launch exactly once");
        Object target = h.record(review.target.packageName, "Middle");
        check("original".equals(((Intent)get(target, "intent")).getStringExtra("review-payload"))
                && get(target, "taskId").equals(get(source, "taskId")),
                "Deferred review retained its caller's mutable Intent payload or task flags");
        check(((Collection<?>)get(h.tasks, "mNativeUiActivities")).isEmpty()
                && (Integer)get(source, "nativeUiCount") == 0, "Completed review leaked a UI reservation");
    }

    private static void legacyReviewCancellation() throws Exception {
        for (int choice : new int[]{0, -1}) {
            ReviewFixture review = new ReviewFixture("cancel" + -choice);
            Harness h = review.h; Object source = reviewSource(review);
            review.choice = choice;
            returnsBeforeConsent(review, () -> h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null,
                    review.intent(), null, (IBinder)get(source, "token"), "legacy-result", 76,
                    0, null, null) == ActivityManager.START_SUCCESS, "For-result review rejected")));
            h.acknowledge("activityPaused", source); review.choose();
            List<android.app.ResultInfo> results = reviewResults(h, source);
            check(review.pending() && review.targetRecords() == 0 && results.size() == 1
                    && results.get(0).mRequestCode == 76 && "legacy-result".equals(results.get(0).mResultWho)
                    && results.get(0).mResultCode == android.app.Activity.RESULT_CANCELED,
                    "Dismissed/unavailable review ran a target, changed permissions or lost cancellation");
            check(((Collection<?>)get(h.tasks, "mNativeUiActivities")).isEmpty(),
                    "Canceled review retained its native activity reservation");
        }
    }

    private static void legacyReviewGenerations() throws Exception {
        for (String retired : List.of("target", "caller", "component", "delegation")) {
            ReviewFixture review = new ReviewFixture("retire" + retired);
            Harness h = review.h;
            java.util.concurrent.atomic.AtomicBoolean live = new java.util.concurrent.atomic.AtomicBoolean(true);
            returnsBeforeConsent(review, () -> check(startFromCreator(h, PKG, live::get,
                    review.intent().addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) == ActivityManager.START_SUCCESS,
                    "Verified-creator review rejected"));
            switch (retired) {
                case "target" -> publishFixtureCode(h, review.target.packageName,
                        ReviewFixture.legacyCode(review.target.packageName, review.target.uid()));
                case "caller" -> publishFixtureCode(h, PKG, code(PKG, UID));
                case "component" -> {
                    Method disable = ApkPackage.class.getDeclaredMethod("setComponentEnabledState", String.class, int.class);
                    disable.setAccessible(true);
                    disable.invoke(review.target, review.target.packageName + ".Middle",
                            android.content.pm.PackageManager.COMPONENT_ENABLED_STATE_DISABLED);
                }
                case "delegation" -> live.set(false);
            }
            review.choose();
            check(review.targetRecords() == 0 && review.targetThread.launches(null) == 0
                    && ((Collection<?>)get(h.tasks, "mNativeUiActivities")).isEmpty(),
                    "Retired " + retired + " authority launched after review");
            if (retired.equals("target")) check(review.prompts == 0,
                    "Queued review prompted for retired target code");
        }
    }

    private static void legacyReviewBatch() throws Exception {
        for (boolean approve : new boolean[]{false, true}) {
            ReviewFixture review = new ReviewFixture("batch" + approve);
            Harness h = review.h;
            returnsBeforeConsent(review, () -> check(h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                    review.intent(), launch("Top")) == ActivityManager.START_SUCCESS, "Review batch rejected"));
            Object root = h.record("Root");
            check(h.records().size() == 1 && h.thread.launches(root) == 1 && review.targetRecords() == 0
                    && (Integer)get(h.tasks, "mStackPublications") == 0,
                    "Pending batch lost its accepted prefix, published its suffix, or retained a global history barrier");
            h.acknowledge("activityPaused", root);
            review.choice = approve ? 2 : 0; review.choose();
            check((Integer)get(h.tasks, "mStackPublications") == 0 && h.records().contains(root),
                    "Review continuation stranded its batch or erased accepted history");
            if (approve) {
                check(h.records().size() == 3 && review.targetRecords() == 1 && h.record("Top") != null
                        && h.thread.launches(h.record("Top")) == 1 && review.targetThread.launches(null) == 0,
                        "Approved review did not resume exactly its suspended batch suffix");
                h.acknowledge("activityResumed", h.record("Top")); h.finish(h.record("Top"));
                check(review.targetThread.launches(null) == 1,
                        "Back did not realize approved legacy history exactly once");
            } else check(h.records().size() == 1 && review.pending(),
                    "Canceled batch review published a later member");
        }
    }

    private static void legacyReviewRevokedPermission() throws Exception {
        ReviewFixture review = new ReviewFixture("revokedpermission");
        Harness h = review.h;
        publishFixtureCode(h, PKG, code(PKG, UID, 36, true));
        review.initialize();
        review.policy.grantRuntimePermission(PKG, ReviewFixture.CAMERA, "default:0", 0);
        returnsBeforeConsent(review, () -> check(h.startOne(launch(review.target.packageName, "Guarded")
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null) == ActivityManager.START_SUCCESS,
                "Granted component permission did not admit review"));
        review.policy.revokeRuntimePermission(PKG, ReviewFixture.CAMERA, "default:0", 0, "review fixture");
        review.choose();
        check(review.targetRecords() == 0 && review.targetThread.launches(null) == 0,
                "A component permission revoked during consent still authorized its target");
    }

    /** Review is an accepted system activity; process exit does not replace creator-package authority. */
    private static void legacyReviewAcceptedCallerExit() throws Exception {
        ReviewFixture review = new ReviewFixture("callerexit");
        Harness h = review.h;
        returnsBeforeConsent(review, () -> check(h.startOne(review.intent().addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                null) == ActivityManager.START_SUCCESS, "Review was not admitted before caller exit"));
        set(h.process, "exiting", true);
        review.choose();
        check(review.targetRecords() == 1 && review.targetThread.launches(null) == 1,
                "Accepted review depended on its caller process after admission");
    }

    /** Preserve the exact one-time standalone process enrollment across the asynchronous choice. */
    private static void legacyReviewStandalone() throws Exception {
        // Successful bindApplication needs Android's real ApplicationSharedMemory
        // native region. The host exercises retirement; Windows also executes the
        // complete binding and acknowledges the real launch transaction.
        for (boolean retire : realBinder ? new boolean[]{false, true} : new boolean[]{true}) {
            ReviewFixture review = new ReviewFixture("standalone" + retire);
            Harness h = review.h;
            Object process = null;
            for (Object candidate : (List<?>)get(h.tasks, "mProcesses")) {
                if (review.target.packageName.equals(get(candidate, "packageName"))) process = candidate;
            }
            check(process != null, "No constructed standalone process");
            final Object bootstrap = process;
            set(bootstrap, "packageName", null); set(bootstrap, "processName", null);
            set(bootstrap, "packageCode", null); set(bootstrap, "ready", false);
            Intent intent = review.intent().setAction(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            java.util.concurrent.atomic.AtomicReference<android.app.WaitResult> result = new java.util.concurrent.atomic.AtomicReference<>();
            java.util.concurrent.atomic.AtomicReference<Throwable> failure = new java.util.concurrent.atomic.AtomicReference<>();
            CountDownLatch returned = new CountDownLatch(1);
            Thread waiter = new Thread(() -> {
                long identity = Binder.clearCallingIdentity();
                try {
                    Binder.restoreCallingIdentity(((long)review.target.uid() << 32) | (PID + 30));
                    result.set(h.api.startActivityAndWait(review.targetThread, review.target.packageName, null,
                            intent, null, null, null, 0, 0, null, null, 0));
                } catch (Throwable problem) { failure.set(problem); }
                finally { Binder.restoreCallingIdentity(identity); returned.countDown(); }
            });
            waiter.setDaemon(true); waiter.start();
            boolean reached = review.queued.await(5, TimeUnit.SECONDS);
            if (!reached && failure.get() != null) throw new AssertionError("Standalone admission failed", failure.get());
            check(reached && returned.getCount() == 1 && get(bootstrap, "packageName") == null
                    && review.targetRecords() == 0,
                    "Standalone wait returned or bound its package before consent");
            if (retire) set(bootstrap, "exiting", true);
            review.choose();
            if (retire) check(review.targetRecords() == 0 && get(bootstrap, "packageName") == null,
                    "Retired standalone process was enrolled after permission review");
            else {
                Object activity = h.record(review.target.packageName, "Middle");
                check(review.targetRecords() == 1 && get(activity, "app") == bootstrap
                        && review.target.packageName.equals(get(bootstrap, "packageName")),
                        "Standalone review spawned/replaced its authenticated initial process");
                Method attached = h.tasks.getClass().getDeclaredMethod("finishAttachApplication", int.class);
                attached.setAccessible(true); attached.invoke(h.tasks, PID + 30);
                h.acknowledge("activityResumed", activity); h.acknowledge("activityIdle", activity);
            }
            check(returned.await(5, TimeUnit.SECONDS), "Standalone wait did not complete after review/launch");
            if (failure.get() != null) throw new AssertionError("Standalone wait failed", failure.get());
            check(result.get().result == (retire ? ActivityManager.START_CANCELED : ActivityManager.START_SUCCESS)
                    && (retire || result.get().who != null && result.get().who.equals(intent.getComponent())
                            && !result.get().timeout),
                    "Standalone wait lost the actual reviewed launch outcome");
        }
    }

    private static void legacyReviewHostReceipt() throws Exception {
        for (boolean approve : new boolean[]{false, true}) {
            ReviewFixture review = new ReviewFixture("host" + approve);
            Harness h = review.h;
            java.util.concurrent.atomic.AtomicReference<Object> result = new java.util.concurrent.atomic.AtomicReference<>();
            java.util.concurrent.atomic.AtomicReference<Throwable> failure = new java.util.concurrent.atomic.AtomicReference<>();
            CountDownLatch returned = new CountDownLatch(1);
            Thread host = new Thread(() -> {
                try {
                    Method start = h.tasks.getClass().getDeclaredMethod("startActivityForHost", Intent.class);
                    start.setAccessible(true); result.set(start.invoke(h.tasks, review.intent()));
                } catch (Throwable problem) { failure.set(problem); }
                finally { returned.countDown(); }
            });
            host.setDaemon(true); host.start();
            check(review.queued.await(5, TimeUnit.SECONDS) && returned.getCount() == 1,
                    "Host returned an unidentified launch before consent");
            review.choice = approve ? 2 : 0; review.choose();
            if (approve) {
                Object activity = h.record(review.target.packageName, "Middle");
                h.acknowledge("activityResumed", activity); h.acknowledge("activityIdle", activity);
            }
            check(returned.await(5, TimeUnit.SECONDS), "Host launch receipt did not finish after review");
            if (failure.get() != null) throw new AssertionError("Host review launch failed", failure.get());
            android.app.WaitResult waited = (android.app.WaitResult)get(result.get(), "result");
            if (approve) check(waited.result == ActivityManager.START_SUCCESS && waited.who != null
                    && (Integer)get(result.get(), "taskId") >= 0 && get(result.get(), "exitReceipt") != null,
                    "Host consent lost its real target/task launch receipt");
            else check(waited.result == ActivityManager.START_CANCELED && (Integer)get(result.get(), "taskId") < 0,
                    "Canceled host review reported a successful launch receipt");
        }
    }

    private static void legacyReviewForwardedResult() throws Exception {
        for (int trampolineState : new int[]{0, 1, 2}) {
        for (boolean approve : new boolean[]{false, true}) {
            ReviewFixture review = new ReviewFixture("forward" + approve + "state" + trampolineState);
            Harness h = review.h; Object root = reviewSource(review);
            h.asApp(() -> check(h.api.startActivity(h.thread, PKG, null, launch("Other"), null,
                    (IBinder)get(root, "token"), "forward-owner", 89, 0, null, null)
                    == ActivityManager.START_SUCCESS, "Forwarding trampoline rejected"));
            Object trampoline = h.record("Other"); h.acknowledge("activityPaused", root);
            h.acknowledge("activityResumed", trampoline);
            returnsBeforeConsent(review, () -> check(h.startOne(review.intent().addFlags(
                    Intent.FLAG_ACTIVITY_FORWARD_RESULT), trampoline) == ActivityManager.START_SUCCESS,
                    "Forwarded review rejected"));
            check(get(trampoline, "resultTo") == null, "Review failed to consume its forwarded result route");
            h.acknowledge("activityPaused", trampoline);
            if (trampolineState != 0) {
                h.finish(trampoline);
                if (trampolineState == 2) {
                    h.acknowledge("activityDestroyed", trampoline);
                    check(!h.records().contains(trampoline), "Forwarding trampoline remained in task history");
                } else check((Boolean)get(trampoline, "finishing"), "Trampoline did not enter finishing state");
            }
            review.choice = approve ? 2 : 0; review.choose();
            if (approve) {
                Object target = h.record(review.target.packageName, "Middle");
                check(get(target, "resultTo") == root && (Integer)get(target, "requestCode") == 89
                        && "forward-owner".equals(get(target, "resultWho"))
                        && get(target, "taskId").equals(get(root, "taskId"))
                        && reviewResults(h, root).isEmpty(), "Approved review lost or canceled its forwarded route");
            } else {
                if (trampolineState == 0) h.finish(trampoline);
                List<android.app.ResultInfo> results = reviewResults(h, root);
                check(results.size() == 1 && results.get(0).mRequestCode == 89
                        && "forward-owner".equals(results.get(0).mResultWho)
                        && results.get(0).mResultCode == android.app.Activity.RESULT_CANCELED,
                        "Forwarded review canceled the wrong activity or delivered twice");
            }
        }
        }
    }

    /** IActivityClientController.onBackPressed on a task's root; true if it asked to finish. */
    private static boolean backOnRoot(Harness h, Object root) throws Exception {
        boolean[] finish = new boolean[1];
        android.app.IRequestFinishCallback callback = new android.app.IRequestFinishCallback.Stub() {
            @Override public void requestFinish() { finish[0] = true; }
        };
        h.asApp(() -> h.api.getActivityClientController().onBackPressed((IBinder) get(root, "token"), callback));
        return finish[0];
    }

    /**
     * Back with nothing left to go back to (Activity.onBackPressed on a task's root, as
     * OnBackPressedDispatcher's fallback): the root finishes, unless home launched its task
     * with the launcher intent, whose task moves to the back (ActivityClientController).
     */
    private static void backOnTaskRoot() throws Exception {
        Harness h = new Harness();
        h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                .setAction(Intent.ACTION_SEND));
        Object root = h.record("Root");
        h.acknowledge("activityResumed", root);
        java.util.Set<Integer> hidden = (java.util.Set<Integer>) get(h.tasks, "mHiddenTasks");
        int task = (Integer) get(root, "taskId");
        check(backOnRoot(h, root) && !hidden.contains(task),
                "Back on a task root another app started did not finish it");
        expectUpRecreation(h, root, PKG, false, "Same-affinity Up must stay in an ordinary task");
        expectUpRecreation(h, root, PKG + ".other", true,
                "A different destination affinity must rebuild the parent stack");
        expectUpRecreation(h, root, null, true,
                "An affinity-less destination never matches the task, so Up recreates it");
        expectUpRecreation(h, null, PKG + ".other", false, "An unknown token cannot recreate a task");

        Harness home = new Harness();
        home.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                .setAction(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER));
        Object main = home.record("Root");
        home.acknowledge("activityResumed", main);
        Field from = main.getClass().getDeclaredField("launchedFromPackage");
        from.setAccessible(true);
        from.set(main, "com.gesher.launcher");
        java.util.Set<Integer> homeHidden = (java.util.Set<Integer>) get(home.tasks, "mHiddenTasks");
        check(!backOnRoot(home, main) && homeHidden.contains((Integer) get(main, "taskId")),
                "Back on an app opened from home did not move its task to the back");
        check(!(Boolean) get(main, "finishing"), "Back on an app opened from home finished it");

        // The launcher intent from another app (not home): the root finishes.
        Harness other = new Harness();
        other.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                .setAction(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER));
        Object notHome = other.record("Root");
        other.acknowledge("activityResumed", notHome);
        from.set(notHome, "com.example.other");
        java.util.Set<Integer> otherHidden = (java.util.Set<Integer>) get(other.tasks, "mHiddenTasks");
        check(backOnRoot(other, notHome) && !otherHidden.contains((Integer) get(notHome, "taskId")),
                "Back on a launcher-intent root another app started did not finish it");

        // Not the root: an activity on top of a root home launched finishes, the task stays.
        Harness top = new Harness();
        top.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                .setAction(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER));
        Object topRoot = top.record("Root");
        top.acknowledge("activityResumed", topRoot);
        from.set(topRoot, "com.gesher.launcher");
        top.start(launch("Top"));
        Object above = top.record("Top");
        top.acknowledge("activityResumed", above);
        check(get(above, "taskId").equals(get(topRoot, "taskId")), "Top did not start in Root's task");
        java.util.Set<Integer> topHidden = (java.util.Set<Integer>) get(top.tasks, "mHiddenTasks");
        check(backOnRoot(top, above) && !topHidden.contains((Integer) get(above, "taskId")),
                "Back on an activity above a root home launched moved its task to the back");
    }

    private static void noHistoryOnOpaqueCover() throws Exception {
        for (int scenario = 0; scenario < 3; scenario++) {
            Harness h = new Harness();
            h.startOne(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), null);
            Object root = h.record("Root");
            h.acknowledge("activityResumed", root);
            boolean declared = scenario == 1;
            String name = declared ? "NoHistory" : "Middle";
            Intent ephemeral = launch(name);
            if (!declared) ephemeral.addFlags(Intent.FLAG_ACTIVITY_NO_HISTORY);
            h.startOne(ephemeral, root);
            Object middle = h.record(name);
            h.acknowledge("activityPaused", root);
            h.acknowledge("activityResumed", middle);
            h.acknowledgeStopped(root);
            h.startOne(launch("Top"), middle);
            Object top = h.record("Top");
            boolean translucent = scenario == 2;
            if (translucent) set(top, "translucent", true);
            h.acknowledge("activityPaused", middle);
            h.acknowledge("activityResumed", top);
            if (translucent) {
                check(!(Boolean)get(middle, "finishing") && h.thread.items(StopActivityItem.class, middle) == 0,
                        "A visible no-history activity finished under a translucent child");
                h.finish(top);
                check("RESUMING".equals(h.state(middle)) && h.thread.launches(middle) == 1,
                        "Back could not resume the still-visible no-history activity");
                continue;
            }
            check((Boolean)get(middle, "finishing") && h.thread.items(StopActivityItem.class, middle) == 1,
                    "A fully covered no-history activity remained in task history");
            h.acknowledgeStopped(middle);
            h.acknowledge("activityDestroyed", middle);
            int resumes = h.thread.items(ResumeActivityItem.class, root);
            h.finish(top);
            check(!h.records().contains(middle) && h.thread.items(ResumeActivityItem.class, root) == resumes + 1,
                    "Back did not return directly to the root below the removed no-history activity");
        }
    }

    private static void restoreTaskWhilePausing() throws Exception {
        for (int scenario = 0; scenario < 3; scenario++) {
            Harness h = new Harness();
            h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            Object root = h.record("Root");
            h.acknowledge("activityResumed", root);
            IBinder token = (IBinder)get(root, "token");
            int task = (Integer)get(root, "taskId");
            int resumes = h.thread.items(ResumeActivityItem.class, root);
            h.asApp(() -> check(h.api.getActivityClientController().moveActivityTaskToBack(token, true),
                    "Task did not move to the back"));
            check("PAUSING".equals(h.state(root)) && h.thread.items(PauseActivityItem.class, root) == 1,
                    "Moving to the back did not publish one pause");

            // Exercise both an app's request and a legitimate desktop activation.
            int flags = scenario == 1 ? MOVE_TASK_FROM_WINDOW : 0;
            h.asApp(() -> h.api.moveTaskToFront(h.thread, PKG, task, flags, null));
            check(h.thread.items(ResumeActivityItem.class, root) == resumes,
                    "Task resumed before the outstanding pause completed");
            boolean hiddenAgain = scenario == 2;
            if (hiddenAgain) {
                h.asApp(() -> check(h.api.getActivityClientController().moveActivityTaskToBack(token, true),
                        "The intervening hide was rejected"));
            }
            h.acknowledge("activityPaused", root);
            h.acknowledge("activityPaused", root);
            if (hiddenAgain) {
                check(h.thread.items(ResumeActivityItem.class, root) == resumes
                                && h.thread.items(StopActivityItem.class, root) == 1,
                        "A newer move to the back did not retire the queued foreground request");
                h.acknowledgeStopped(root);
                h.asApp(() -> h.api.moveTaskToFront(h.thread, PKG, task, 0, null));
            }
            check("RESUMING".equals(h.state(root))
                            && h.thread.items(ResumeActivityItem.class, root) == resumes + 1
                            && h.thread.launches(root) == 1,
                    "The restored live task did not resume once after the pause");
        }
    }

    private static void pendingStacks() throws Exception {
        Harness h = new Harness();
        Object singleton = field(ActivityManager.class, "IActivityManagerSingleton").get(null);
        Field instance = field(android.util.Singleton.class, "mInstance");
        Object previous = instance.get(singleton);
        Field current = field(ActivityThread.class, "sCurrentActivityThread");
        Object previousThread = current.get(null);
        try {
            ActivityThread frameworkThread = (ActivityThread)UNSAFE.allocateInstance(ActivityThread.class);
            Class<?> appThreadType = Class.forName("android.app.ActivityThread$ApplicationThread");
            set(frameworkThread, "mAppThread", make(appThreadType, new Class<?>[]{ActivityThread.class}, frameworkThread));
            current.set(null, frameworkThread);
            IActivityManager manager = h.am;
            if (realBinder) {
                IBinder target = StandIn.of(IActivityManager.class, h.am).asBinder();
                manager = IActivityManager.Stub.asInterface(new Binder() {
                    @Override public IInterface queryLocalInterface(String descriptor) { return null; }
                    @Override protected boolean onTransact(int code, Parcel request, Parcel reply, int flags)
                            throws RemoteException { return target.transact(code, request, reply, flags); }
                });
            }
            instance.set(singleton, manager);
            final PendingIntent[] pending = new PendingIntent[1];
            h.asApp(() -> pending[0] = TaskStackBuilder.create(h.context())
                    .addNextIntent(launch("Root")).addNextIntent(launch("Middle")).addNextIntent(launch("Top"))
                    .getPendingIntent(601, PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_ONE_SHOT));
            h.asApp(() -> pending[0].send());
            check(h.records().size() == 3 && h.thread.launches(null) == 1
                    && h.thread.launches(h.record("Top")) == 1, "Public PendingIntent lost/developed eager parents");
            check(PKG.equals(get(h.record("Root"), "launchedFromPackage"))
                    && PKG.equals(get(h.record("Top"), "launchedFromPackage")), "Pending stack lost creator");
            rejects(PendingIntent.CanceledException.class, () -> h.asApp(() -> pending[0].send()));
            check(h.records().size() == 3, "One-shot token created another stack");
            final PendingIntent[] denied = new PendingIntent[1];
            h.asApp(() -> denied[0] = PendingIntent.getActivities(h.context(), 602,
                    new Intent[]{launch(PKG + ".second", "Private").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Other")},
                    PendingIntent.FLAG_IMMUTABLE));
            h.asApp(() -> denied[0].send());
            check(h.records().size() == 3 && h.thread.launches(null) == 1,
                    "Pending activity stack skipped a denied parent or granted holder/system authority");
            ActivityOptions taskOptions = ActivityOptions.makeBasic();
            taskOptions.setLaunchTaskId((Integer)get(h.record("Top"), "taskId"));
            Intent[] optionStack = {launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK), launch("Other")};
            h.asApp(() -> denied[0] = PendingIntent.getActivities(h.context(), 603,
                    optionStack, PendingIntent.FLAG_IMMUTABLE, taskOptions.toBundle()));
            long systemIdentity = Binder.clearCallingIdentity();
            try { denied[0].send(); } finally { Binder.restoreCallingIdentity(systemIdentity); }
            check(h.records().size() == 3, "System sender elevated unprivileged creator task options");
            systemIdentity = Binder.clearCallingIdentity();
            try { denied[0] = PendingIntent.getActivities(h.context(), 604,
                    optionStack, PendingIntent.FLAG_IMMUTABLE); }
            finally { Binder.restoreCallingIdentity(systemIdentity); }
            h.asApp(() -> denied[0].send(h.context(), 0, null, null, null, null, taskOptions.toBundle()));
            check(h.records().size() == 3, "Holder options borrowed a system token's task-placement authority");
        } finally { current.set(null, previousThread); instance.set(singleton, previous); }
    }

    /** Combined lazy-history/URI admission: grants follow the reused record token. */
    private static void reorderedUriOwner() throws Exception {
        Harness h = new Harness();
        String creator = PKG + ".second";
        android.net.Uri uri = android.net.Uri.parse("content://" + creator + ".grants/item");
        Method access = type("UriGrants").getDeclaredMethod("canAccess", ApkPackage.class,
                android.net.Uri.class, int.class, int.class); access.setAccessible(true);
        Method service = h.tasks.getClass().getDeclaredMethod("uriGrants"); service.setAccessible(true);
        Object grants = service.invoke(h.tasks);
        check(!(Boolean)access.invoke(grants, h.owner, uri, Intent.FLAG_GRANT_READ_URI_PERMISSION, 0),
                "Target unexpectedly owns another package's provider");
        check(startFromCreator(h, creator, () -> true,
                launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), launch("Middle"),
                launch("Root").setData(uri).addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
                        | Intent.FLAG_GRANT_READ_URI_PERMISSION)) == ActivityManager.START_SUCCESS,
                "URI reorder batch rejected");
        Object root = h.record("Root"), middle = h.record("Middle");
        check(h.records().size() == 2 && h.records().get(1) == root && h.thread.launches(root) == 1
                && h.thread.launches(middle) == 0, "URI reorder broke lazy history or duplicated record");
        check((Boolean)access.invoke(grants, h.owner, uri, Intent.FLAG_GRANT_READ_URI_PERMISSION, 0),
                "Reused activity did not receive its requested URI grant");
        check(grantCount(grants) == 1
                && ((java.util.Map<?, ?>)get(grants, "mOwned")).containsKey(get(root, "token")),
                "URI grant is not owned by the reordered destination token");
        Intent denied = launch("Middle").setData(uri).addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
                | Intent.FLAG_GRANT_READ_URI_PERMISSION);
        denied.setClipData(android.content.ClipData.newRawUri("denied",
                android.net.Uri.parse("content://1@" + creator + ".grants/denied")));
        try {
            startFromCreator(h, creator, () -> true, denied);
            throw new AssertionError("Invalid URI reordered an admitted task");
        } catch (java.lang.reflect.InvocationTargetException failure) {
            check(failure.getCause() instanceof SecurityException, "Wrong invalid-URI launch outcome");
        }
        check(h.records().size() == 2 && h.records().get(1) == root && grantCount(grants) == 1,
                "Invalid URI changed task order or existing grants");
        h.acknowledge("activityResumed", root); h.finish(root); h.acknowledge("activityDestroyed", root);
        check(!(Boolean)access.invoke(grants, h.owner, uri, Intent.FLAG_GRANT_READ_URI_PERMISSION, 0),
                "Destroyed reordered activity leaked its URI grant");
        check(h.thread.launches(middle) == 1, "Removing URI owner did not realize deferred history");
    }

    private static void abandonedUriOwners() throws Exception {
        for (boolean failedStart : new boolean[]{false, true}) {
            Harness h = new Harness();
            String creator = PKG + ".second", target = PKG + ".third";
            android.net.Uri uri = android.net.Uri.parse("content://" + creator + ".grants/abandoned");
            if (failedStart) {
                Class<?> starterType = type("ActivityTaskManagerService$ProcessStarter");
                Object starter = java.lang.reflect.Proxy.newProxyInstance(starterType.getClassLoader(),
                        new Class<?>[]{starterType}, (proxy, method, args) -> -1);
                Method install = h.tasks.getClass().getDeclaredMethod("setProcessStarter", starterType);
                install.setAccessible(true); install.invoke(h.tasks, starter);
            }
            startFromCreator(h, creator, () -> true, launch(target, "Root").setData(uri)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_GRANT_READ_URI_PERMISSION));
            Method service = h.tasks.getClass().getDeclaredMethod("uriGrants"); service.setAccessible(true);
            Object grants = service.invoke(h.tasks);
            if (!failedStart) {
                check(grantCount(grants) == 1, "Missing pending-history owner grant");
                Method stop = h.tasks.getClass().getDeclaredMethod("forceStopPackage", String.class);
                stop.setAccessible(true); stop.invoke(h.tasks, target);
            }
            check(grantCount(grants) == 0,
                    "Abandoned activity leaked owner grant after " + (failedStart ? "start failure" : "force stop"));
            check(h.records().isEmpty(), "Abandoned activity history remained after cleanup");
        }
    }

    private static void processDeathUriOwners() throws Exception {
        for (boolean restore : new boolean[]{false, true}) {
            Harness h = new Harness();
            String creator = PKG + ".second";
            android.net.Uri uri = android.net.Uri.parse("content://" + creator + ".grants/death");
            startFromCreator(h, creator, () -> true, launch("Root").setData(uri)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_GRANT_READ_URI_PERMISSION));
            Object root = h.record("Root");
            if (restore) set(root, "savedState", new Bundle());
            Method service = h.tasks.getClass().getDeclaredMethod("uriGrants"); service.setAccessible(true);
            Object grants = service.invoke(h.tasks);
            check(grantCount(grants) == 1, "Missing activity grant before process death");
            Method died = h.tasks.getClass().getDeclaredMethod("processDied", h.process.getClass());
            died.setAccessible(true); died.invoke(h.tasks, h.process);
            check(h.records().contains(root) == restore, "Process death retained/discarded wrong activity record");
            check((grantCount(grants) == 0) != restore,
                    "URI owner lifetime followed process rather than retained activity record");
            if (restore) {
                Method stop = h.tasks.getClass().getDeclaredMethod("forceStopPackage", String.class);
                stop.setAccessible(true); stop.invoke(h.tasks, PKG);
                check(grantCount(grants) == 0, "Force-stopped restorable record leaked grant");
            }
        }
    }

    private static void forceStopTransientUris() throws Exception {
        Harness h = new Harness();
        Method service = h.tasks.getClass().getDeclaredMethod("uriGrants"); service.setAccessible(true);
        Object grants = service.invoke(h.tasks);
        Method prepare = grants.getClass().getDeclaredMethod("prepareIntent", int.class, String.class, Intent.class);
        Method publish = grants.getClass().getDeclaredMethod("publishChecked", IBinder.class, List.class);
        prepare.setAccessible(true); publish.setAccessible(true);
        String second = PKG + ".second", third = PKG + ".third";
        // Global grants use the actual provider UID's validated preparation; the
        // Android system UID cannot directly delegate an unrelated provider URI.
        for (String[] item : new String[][]{{second, PKG, "incoming"},
                {PKG, second, "outgoing"}, {second, third, "unrelated"}}) {
            ApkPackage source = ((com.gesher.server.PackageManagerService)h.packages).get(item[0]);
            Intent intent = new Intent().setData(android.net.Uri.parse("content://" + item[0]
                    + ".grants/" + item[2])).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            publish.invoke(grants, null, prepare.invoke(grants, source.uid(), item[1], intent));
        }
        check(grantCount(grants) == 3, "Transient force-stop fixture did not publish three real grants");
        ((List<?>)get(h.tasks, "mProcesses")).clear(); // Already dead package still needs URI cleanup.
        Method stop = h.tasks.getClass().getDeclaredMethod("forceStopPackage", String.class);
        stop.setAccessible(true); stop.invoke(h.tasks, PKG);
        check(grantCount(grants) == 1 && ((java.util.Map<?, ?>)get(grants, "mOwned")).isEmpty(),
                "Force stop leaked incoming/outgoing ownerless URI grants or removed unrelated grants");
    }

    /** AppWindows.MOVE_TASK_FROM_WINDOW: Gesher's own window activation. */
    private static final int MOVE_TASK_FROM_WINDOW = 0x40000000;

    /** The app's window's setting as the system server holds it (AppWindows.sStarted). */
    @SuppressWarnings("unchecked")
    private static void separateWindows(String pkg, Boolean separate) throws Exception {
        Field started = Class.forName("com.gesher.app.window.AppWindows").getDeclaredField("sStarted");
        started.setAccessible(true);
        java.util.Map<String, Boolean> map = (java.util.Map<String, Boolean>) started.get(null);
        synchronized (map) {
            if (separate == null) map.remove(pkg); else map.put(pkg, separate);
        }
    }

    /**
     * ADR 0088: an app's tasks take turns in one window. A document task coming to the front
     * moves the app's other visible task to the back (paused, stopped, as moveTaskToBack);
     * when the document task finishes, the covered task comes back. Each stays an Android
     * task of its own. With separate windows, nothing is covered.
     */
    @SuppressWarnings("unchecked")
    private static void oneWindowPerApp() throws Exception {
        separateWindows(PKG, false);
        try {
            Harness h = new Harness();
            check(h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
                    == ActivityManager.START_SUCCESS, "Root rejected");
            Object root = h.record("Root");
            h.acknowledge("activityResumed", root);
            Intent document = launch("Doc").setData(android.net.Uri.parse("content://fixture/document/window"));
            check(h.start(document) == ActivityManager.START_SUCCESS, "Document rejected");
            Object doc = h.record("Doc");
            int rootTask = (Integer) get(root, "taskId"), docTask = (Integer) get(doc, "taskId");
            check(rootTask != docTask, "The document did not get a task of its own");
            java.util.Set<Integer> hidden = (java.util.Set<Integer>) get(h.tasks, "mHiddenTasks");
            java.util.Set<Integer> covered = (java.util.Set<Integer>) get(h.tasks, "mAppHiddenTasks");
            check(hidden.contains(rootTask) && covered.contains(rootTask) && !hidden.contains(docTask),
                    "The app's document task did not cover its other task");
            check(h.thread.items(PauseActivityItem.class, root) == 1,
                    "The covered task's resumed activity was not paused");
            // Its window's late activation (a focus event already queued) does not swap back.
            int resumes = h.thread.items(ResumeActivityItem.class, root);
            h.asApp(() -> h.api.moveTaskToFront(h.thread, PKG, rootTask, MOVE_TASK_FROM_WINDOW, null));
            check(hidden.contains(rootTask) && covered.contains(rootTask)
                    && h.thread.items(ResumeActivityItem.class, root) == resumes,
                    "A late activation of the covered task's window swapped the app's tasks");
            h.acknowledge("activityPaused", root);
            check(h.thread.items(StopActivityItem.class, root) == 1,
                    "The covered task's activity was not stopped once paused");
            h.acknowledgeStopped(root);
            check(h.thread.launches(doc) == 1, "The document task's activity was not launched");
            h.acknowledge("activityResumed", doc);
            check(h.api.getTasks(10, false, true, Display.DEFAULT_DISPLAY).size() == 2,
                    "Covering merged or dropped the app's tasks");
            // Back on the document's root finishes it: the covered task comes back.
            int resumesBefore = h.thread.items(ResumeActivityItem.class, root);
            h.finish(doc);
            check(!hidden.contains(rootTask) && !covered.contains(rootTask),
                    "The covered task did not come back when the task in front finished");
            check(h.thread.items(ResumeActivityItem.class, root) > resumesBefore
                    || "RESUMING".equals(h.state(root)) || "RESUMED".equals(h.state(root)),
                    "The task that came back was not resumed");

            // The app's own moveTaskToFront is carried out at once, settling or not.
            Harness ownCall = new Harness();
            ownCall.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            Object ownRoot = ownCall.record("Root");
            ownCall.acknowledge("activityResumed", ownRoot);
            ownCall.start(document);
            Object ownDoc = ownCall.record("Doc");
            int ownRootTask = (Integer) get(ownRoot, "taskId");
            int ownDocTask = (Integer) get(ownDoc, "taskId");
            java.util.Set<Integer> ownHidden = (java.util.Set<Integer>) get(ownCall.tasks, "mHiddenTasks");
            check(ownHidden.contains(ownRootTask), "The document task did not cover the app's task");
            ownCall.asApp(() -> ownCall.api.moveTaskToFront(ownCall.thread, PKG, ownRootTask, 0, null));
            check(!ownHidden.contains(ownRootTask) && ownHidden.contains(ownDocTask),
                    "The app's own moveTaskToFront right after a cover was not carried out");

            // Minimized by the user, the task in front leaves the covered one alone.
            Harness minimized = new Harness();
            minimized.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            Object first = minimized.record("Root");
            minimized.acknowledge("activityResumed", first);
            minimized.start(document);
            Object second = minimized.record("Doc");
            minimized.acknowledge("activityPaused", first);
            minimized.acknowledgeStopped(first);
            minimized.acknowledge("activityResumed", second);
            java.util.Set<Integer> minimizedHidden = (java.util.Set<Integer>) get(minimized.tasks, "mHiddenTasks");
            minimized.asApp(() -> check(minimized.api.getActivityClientController().moveActivityTaskToBack(
                    (IBinder) get(second, "token"), true), "The task in front did not go to the back"));
            minimized.finish(second);
            check(minimizedHidden.contains((Integer) get(first, "taskId")),
                    "A covered task came back although the user had minimized the app's window");

            // Separate windows: the document task is a window of its own, nothing is covered.
            separateWindows(PKG, true);
            Harness separate = new Harness();
            separate.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            Object own = separate.record("Root");
            separate.acknowledge("activityResumed", own);
            separate.start(document);
            java.util.Set<Integer> separateHidden = (java.util.Set<Integer>) get(separate.tasks, "mHiddenTasks");
            check(separateHidden.isEmpty() && separate.thread.items(PauseActivityItem.class, own) == 0,
                    "With separate windows, the app's document task covered its other task");
        } finally {
            separateWindows(PKG, true);
        }
    }

    private static final class CloseProbeActivity extends android.app.Activity {
        int task;
        android.app.ActivityManager manager;
        @Override public String getPackageName() { return PKG; }
        @Override public int getTaskId() { return task; }
        @Override public String getSystemServiceName(Class<?> type) {
            if (type == android.app.ActivityManager.class) return android.content.Context.ACTIVITY_SERVICE;
            throw new AssertionError("Unexpected service type " + type);
        }
        @Override public Object getSystemService(String name) {
            if (android.content.Context.ACTIVITY_SERVICE.equals(name)) return manager;
            throw new AssertionError("Unexpected service " + name);
        }
    }

    @SuppressWarnings("unchecked")
    private static void closeMinimizedAppTasks() throws Exception {
        // Actual current task service and framework AppTask handles. Only Activity lookup
        // and the process-local Win32 minimized set are the declared host boundaries.
        for (int scenario = 0; scenario < 3; scenario++) {
            separateWindows(PKG, false);
            Harness h = new Harness();
            h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            Object root = h.record("Root");
            h.acknowledge("activityResumed", root);
            h.start(launch("Doc").setData(android.net.Uri.parse("content://fixture/close-probe/" + scenario)));
            Object doc = h.record("Doc");
            h.acknowledge("activityPaused", root);
            h.acknowledgeStopped(root);
            h.acknowledge("activityResumed", doc);
            int own = (Integer)get(root, "taskId"), sibling = (Integer)get(doc, "taskId");
            h.asApp(() -> check(h.api.getActivityClientController().moveActivityTaskToBack(
                    (IBinder)get(doc, "token"), true), "Minimized sibling setup was rejected"));
            h.acknowledge("activityPaused", doc);
            h.acknowledgeStopped(doc);
            h.asApp(() -> h.api.moveTaskToFront(h.thread, PKG, own, 0, null));
            h.acknowledge("activityResumed", root);
            java.util.Set<Integer> hidden = (java.util.Set<Integer>)get(h.tasks, "mHiddenTasks");
            java.util.Set<Integer> covered = (java.util.Set<Integer>)get(h.tasks, "mAppHiddenTasks");
            check(hidden.contains(sibling) && !covered.contains(sibling) && live(h, doc),
                    "Sibling is not a real live user-minimized service task");

            Object singleton = field(android.app.ActivityTaskManager.class,
                    "IActivityTaskManagerSingleton").get(null);
            Field instance = field(android.util.Singleton.class, "mInstance");
            Object previous = instance.get(singleton);
            instance.set(singleton, h.api);
            try {
                CloseProbeActivity activity = (CloseProbeActivity)UNSAFE.allocateInstance(CloseProbeActivity.class);
                activity.task = own;
                activity.manager = (android.app.ActivityManager)make(android.app.ActivityManager.class,
                        new Class<?>[]{android.content.Context.class, android.os.Handler.class}, h.context(), null);
                Method close = Class.forName("com.gesher.app.window.WindowSession")
                        .getDeclaredMethod("finishOtherAppTasks", android.app.Activity.class, java.util.Set.class);
                close.setAccessible(true);
                final int current = scenario;
                h.asApp(() -> {
                    java.util.List<android.app.ActivityManager.AppTask> handles = activity.manager.getAppTasks();
                    check(handles.size() == 2, "Actual package-wide task handles missing");
                    if (current == 1) {
                        for (var task : handles) if (task.getTaskInfo().taskId == sibling)
                            task.finishAndRemoveTask();
                    } else {
                        close.invoke(null, activity, current == 0 ? java.util.Set.of(sibling) : java.util.Set.of());
                    }
                });
                boolean remains = live(h, doc);
                System.out.println("CLOSE_PROBE scenario=" + scenario + " minimizedSiblingLive=" + remains
                        + " currentRootLive=" + live(h, root));
                check(live(h, root), "Other-task closure finished its current activity");
                if (scenario == 0) check(remains, "Same-process minimized keep control failed");
                if (scenario == 1) check(!remains, "Ordinary public finishAndRemoveTask must remain unconditional");
                if (scenario == 2) check(remains,
                        "X-close deleted a live user-minimized sibling absent from this process's HWND keep set");
            } finally {
                instance.set(singleton, previous);
                separateWindows(PKG, true);
            }
        }
    }


    private static boolean closeOwnedTask(IBinder handle) throws RemoteException {
        return com.gesher.app.window.AppWindowTasks.finishNonMinimized(appTask(handle).asBinder());
    }

    private static boolean rawWindowClose(IBinder target, String descriptor, boolean trailing,
            int flags, boolean withReply) throws RemoteException {
        Parcel request = Parcel.obtain();
        Parcel reply = withReply ? Parcel.obtain() : null;
        try {
            request.writeInterfaceToken(descriptor);
            if (trailing) request.writeInt(0x4720);
            check(target.transact(com.gesher.app.window.AppWindowTasks.FINISH_NON_MINIMIZED,
                    request, reply, flags), "Conditional-close transaction was not handled");
            if (reply == null) return false;
            reply.readException();
            return reply.readBoolean();
        } finally {
            if (reply != null) reply.recycle();
            request.recycle();
        }
    }

    private static void conditionalCloseProtocol() throws Exception {
        Harness h = new Harness();
        h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        Object root = h.record("Root"); h.acknowledge("activityResumed", root);
        IBinder handle = h.api.getAppTasks(PKG).get(0);
        long identity = Binder.clearCallingIdentity();
        try {
            // Knowing the package UID does not admit an unregistered process. An
            // attached PID also cannot borrow a different UID with its old handle.
            Binder.restoreCallingIdentity(((long)UID << 32) | (PID + 301));
            rejects(SecurityException.class, () -> closeOwnedTask(handle));
            check(live(h, root), "Unknown caller closed the owned task");
            Binder.restoreCallingIdentity(((long)(UID + 1) << 32) | PID);
            rejects(SecurityException.class, () -> closeOwnedTask(handle));
            check(live(h, root), "Mismatched caller UID closed the owned task");
        } finally { Binder.restoreCallingIdentity(identity); }
        // The host does not simulate Parcel. These malformed requests run only in
        // the maintained ART fixture, through the same forced-remote local transport
        // used by the other generated-AIDL controls in this test.
        if (!realBinder) return;
        IBinder transport = appTask(handle).asBinder();
        String descriptor = com.gesher.app.window.AppWindowTasks.DESCRIPTOR;
        h.asApp(() -> {
            rejects(SecurityException.class,
                    () -> rawWindowClose(transport, "android.app.IAppTask", false, 0, true));
            check(live(h, root), "Wrong descriptor changed task lifetime");
            rejects(android.os.BadParcelableException.class,
                    () -> rawWindowClose(transport, descriptor, true, 0, true));
            check(live(h, root), "Trailing transaction data changed task lifetime");
            rejects(IllegalArgumentException.class,
                    () -> rawWindowClose(transport, descriptor, false, IBinder.FLAG_ONEWAY, true));
            check(live(h, root), "One-way conditional close changed task lifetime");
            rejects(IllegalArgumentException.class,
                    () -> rawWindowClose(transport, descriptor, false, 0, false));
            check(live(h, root), "Reply-less conditional close changed task lifetime");
            check(rawWindowClose(transport, descriptor, false, 0, true),
                    "Valid conditional close failed after rejected requests");
        });
        check(!live(h, root), "Valid transaction answered success without closing its task");
    }

    @SuppressWarnings("unchecked")
    private static void conditionalCloseOwnership() throws Exception {
        Harness h = new Harness();
        h.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        Object root = h.record("Root"); h.acknowledge("activityResumed", root);
        IBinder handle = h.api.getAppTasks(PKG).get(0);
        long identity = Binder.clearCallingIdentity();
        try {
            int foreignPid = PID + 100;
            Binder.restoreCallingIdentity(((long)(UID + 1) << 32) | foreignPid);
            Object foreign = make(h.process.getClass(), new Class<?>[]{h.tasks.getClass(), int.class,
                    IApplicationThread.class}, h.tasks, foreignPid, new AppThread());
            set(foreign, "packageName", PKG + ".second");
            set(foreign, "processName", PKG + ".second"); set(foreign, "ready", true);
            ((List<Object>)get(h.tasks, "mProcesses")).add(foreign);
            rejects(SecurityException.class, () -> closeOwnedTask(handle));
            check(live(h, root), "Foreign AppTask holder closed another package's task");
        } finally { Binder.restoreCallingIdentity(identity); }
        h.asApp(() -> check(closeOwnedTask(handle), "Owned non-minimized task was not closed"));
        check(!live(h, root), "Conditional close answered success without finishing its task");
        h.asApp(() -> rejects(IllegalArgumentException.class, () -> closeOwnedTask(handle)));

        // Stop at the real result-preparation PM monitor, after the first minimized check.
        // The actual lifecycle API then minimizes/restores or replaces the owner before commit.
        for (int scenario = 0; scenario < 3; scenario++) {
            Harness race = new Harness();
            race.start(launch("Root").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            Object activity = race.record("Root"); race.acknowledge("activityResumed", activity);
            IBinder task = race.api.getAppTasks(PKG).get(0);
            var failure = new java.util.concurrent.atomic.AtomicReference<Throwable>();
            boolean[] closed = {false};
            Thread close = new Thread(() -> {
                try { race.asApp(() -> closed[0] = closeOwnedTask(task)); }
                catch (Throwable error) { failure.set(error); }
            }, "conditional-window-close-fixture");
            try {
                synchronized (race.packages) {
                    close.start();
                    long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5);
                    boolean preparing = false;
                    do {
                        for (StackTraceElement frame : close.getStackTrace()) {
                            if (frame.getMethodName().equals("finishTogether")) preparing = true;
                        }
                        if (preparing || !close.isAlive()) break;
                        Thread.sleep(1);
                    } while (System.nanoTime() < deadline);
                    check(preparing && close.getState() == Thread.State.BLOCKED,
                            "Conditional close never reached its real pre-commit monitor");
                    if (scenario == 2) {
                        publishFixtureCode(race, PKG, code(PKG, UID));
                    } else {
                        race.asApp(() -> check(race.api.getActivityClientController().moveActivityTaskToBack(
                                (IBinder)get(activity, "token"), true), "Concurrent minimize was rejected"));
                        if (scenario == 1) race.asApp(() -> race.api.moveTaskToFront(race.thread, PKG,
                                (Integer)get(activity, "taskId"), 0, null));
                    }
                }
            } finally { close.join(5000); }
            check(!close.isAlive(), "Conditional task close did not retire");
            if (failure.get() != null) throw new AssertionError("Concurrent close failed", failure.get());
            check(closed[0] == (scenario == 1),
                    "Conditional close did not use the minimized/owner state at lifecycle commit: " + scenario);
            check(live(race, activity) == (scenario != 1),
                    "Conditional close changed a minimized/retired task or lost a restored close: " + scenario);
        }
    }

    /** Spawner boundary only: no child/PID is invented by this service admission fixture. */
    private static final class ModeStart implements AutoCloseable {
        final CountDownLatch entered = new CountDownLatch(1), release = new CountDownLatch(1);
        final java.util.concurrent.atomic.AtomicReference<Throwable> failure =
                new java.util.concurrent.atomic.AtomicReference<>();
        volatile List<String> environment;
        volatile long sequence;
        Thread thread;
        void ready() throws Exception {
            check(entered.await(5, TimeUnit.SECONDS), "Process admission never reached the spawner");
            if (failure.get() != null) throw new AssertionError("Admission failed", failure.get());
        }
        boolean separate() { return environment.contains("GESHER_SEPARATE_WINDOWS=1"); }
        @Override public void close() throws Exception {
            release.countDown();
            thread.join(5000);
            check(!thread.isAlive(), "Failed-spawn admission thread did not retire");
            if (failure.get() != null) throw new AssertionError("Admission failed", failure.get());
        }
    }

    @SuppressWarnings("unchecked")
    private static List<String> admittedEnvironment(Harness h, String pkg, long sequence) throws Exception {
        try {
            Method mode = h.tasks.getClass().getDeclaredMethod("appWindowsEnvironment", String.class, long.class);
            mode.setAccessible(true);
            try { return (List<String>)mode.invoke(h.tasks, pkg, sequence); }
            catch (java.lang.reflect.InvocationTargetException e) {
                if (e.getCause() instanceof RuntimeException failure) throw failure;
                throw e;
            }
        } catch (NoSuchMethodException oldSource) {
            // Exact old-source control: this was SystemServer's actual spawner call.
            return (List<String>)Class.forName("com.gesher.app.window.AppWindows")
                    .getMethod("environment", String.class).invoke(null, pkg);
        }
    }

    private static java.util.Map<String, ModeStart> modeStarter(Harness h) throws Exception {
        java.util.Map<String, ModeStart> starts = new java.util.concurrent.ConcurrentHashMap<>();
        Class<?> starter = type("ActivityTaskManagerService$ProcessStarter");
        Object proxy = java.lang.reflect.Proxy.newProxyInstance(starter.getClassLoader(),
                new Class<?>[]{starter}, (self, method, args) -> {
                    if (!method.getName().equals("start") || args.length != 5) {
                        throw new AssertionError("Unexpected process starter call: " + method);
                    }
                    ModeStart pending = starts.get((String)args[1]);
                    if (pending == null) throw new AssertionError("Unrequested process " + args[1]);
                    try {
                        pending.sequence = (Long)args[2];
                        pending.environment = admittedEnvironment(h, (String)args[0], pending.sequence);
                        pending.entered.countDown();
                        if (!pending.release.await(10, TimeUnit.SECONDS)) {
                            throw new AssertionError("Admission fixture release timed out");
                        }
                        return -1; // A real failed spawn result: exercise the actual rollback.
                    } catch (Throwable failure) {
                        pending.failure.set(failure); pending.entered.countDown(); throw failure;
                    }
                });
        Method install = h.tasks.getClass().getDeclaredMethod("setProcessStarter", starter);
        install.setAccessible(true); install.invoke(h.tasks, proxy);
        return starts;
    }

    private static ModeStart beginModeStart(Harness h, java.util.Map<String, ModeStart> starts,
            String pkg, String process) throws Exception {
        ModeStart pending = new ModeStart();
        starts.put(process, pending);
        Method start = h.tasks.getClass().getDeclaredMethod("startProcess", String.class, String.class, String.class);
        start.setAccessible(true);
        pending.thread = new Thread(() -> {
            try { start.invoke(h.tasks, pkg, process, "window-mode-contract"); }
            catch (Throwable failure) { pending.failure.set(failure); pending.entered.countDown(); }
        }, "window-mode-admission-fixture");
        pending.thread.start();
        return pending;
    }

    private static void retireModeProcess(Harness h) throws Exception {
        Method died = h.tasks.getClass().getDeclaredMethod("processDied", h.process.getClass());
        died.setAccessible(true); died.invoke(h.tasks, h.process);
    }

    @SuppressWarnings("unchecked")
    private static boolean retainedWindowMode(String pkg) throws Exception {
        java.util.Map<String, Boolean> map = (java.util.Map<String, Boolean>)field(
                Class.forName("com.gesher.app.window.AppWindows"), "sStarted").get(null);
        synchronized (map) { return map.containsKey(pkg); }
    }

    /** Actual saved preferences and ATM pending/live records, with a failed OS-spawn boundary. */
    private static void packageWindowModeLifetime() throws Exception {
        boolean saved = com.gesher.app.window.AppWindows.saved(PKG);
        String other = PKG + ".second";
        boolean otherSaved = com.gesher.app.window.AppWindows.saved(other);
        try {
            separateWindows(PKG, null);
            com.gesher.app.window.AppWindows.save(PKG, false);
            Harness h = new Harness();
            retireModeProcess(h); // Retire the harness's pre-admitted process through real cleanup.
            var starts = modeStarter(h);
            try (ModeStart first = beginModeStart(h, starts, PKG, PKG + ":first")) {
                first.ready();
                check(!first.separate(), "First package lifetime did not capture the shared default");
                com.gesher.app.window.AppWindows.save(PKG, true);
                try (ModeStart second = beginModeStart(h, starts, PKG, PKG + ":second")) {
                    second.ready();
                    check(!second.separate() && !com.gesher.app.window.AppWindows.separate(PKG),
                            "Saved next-start setting changed an overlapping pending package lifetime");
                    check(second.environment.equals(first.environment),
                            "The same package's pending processes received different mode environments");
                    rejects(IllegalStateException.class,
                            () -> admittedEnvironment(h, other, second.sequence));
                    com.gesher.app.window.AppWindows.save(other, true);
                    try (ModeStart unrelated = beginModeStart(h, starts, other, other + ":one")) {
                        unrelated.ready();
                        check(unrelated.separate(), "Another package inherited the first package's mode");
                    }
                    check(!retainedWindowMode(other), "Failed unrelated spawn retained an ownerless mode");
                }
                check(!com.gesher.app.window.AppWindows.separate(PKG),
                        "One failed pending start retired another pending owner's mode");
            }
            check(((java.util.Map<?, ?>)get(h.tasks, "mStarting")).isEmpty()
                    && !retainedWindowMode(PKG), "Last failed spawn leaked pending mode state");
            try (ModeStart next = beginModeStart(h, starts, PKG, PKG + ":next")) {
                next.ready();
                check(next.separate(), "The next package lifetime did not pick up the saved setting");
            }
            check(!retainedWindowMode(PKG), "Repeated failed starts retained package entries");

            // An already admitted process keeps the choice after every pending start fails.
            Harness live = new Harness();
            separateWindows(PKG, false);
            try { set(live.process, "separateWindows", false); }
            catch (NoSuchFieldException oldSource) { /* old process has no captured mode */ }
            var liveStarts = modeStarter(live);
            try (ModeStart extra = beginModeStart(live, liveStarts, PKG, PKG + ":extra")) {
                extra.ready();
                check(!extra.separate(), "Additional process ignored its still-live package owner");
            }
            check(!com.gesher.app.window.AppWindows.separate(PKG),
                    "Failed extra process replaced the live package's mode");
            retireModeProcess(live);
            check(!retainedWindowMode(PKG) && com.gesher.app.window.AppWindows.separate(PKG),
                    "The last live owner did not retire its captured mode");
            check(!retainedWindowMode(PKG), "An idle-package query retained a permanent mode record");

            // A queued admission belongs to its exact package code, not a later replacement.
            Harness stale = new Harness(); retireModeProcess(stale);
            var staleStarts = modeStarter(stale);
            try (ModeStart pending = beginModeStart(stale, staleStarts, PKG, PKG + ":stale")) {
                pending.ready();
                publishFixtureCode(stale, PKG, code(PKG, UID));
                rejects(IllegalStateException.class,
                        () -> admittedEnvironment(stale, PKG, pending.sequence));
            }
            check(!retainedWindowMode(PKG), "Retired package admission leaked its mode");
        } finally {
            com.gesher.app.window.AppWindows.save(PKG, saved);
            com.gesher.app.window.AppWindows.save(other, otherSaved);
            separateWindows(PKG, true); separateWindows(other, null);
        }
    }

    public static int run(boolean binder, String selected) throws Exception {
        realBinder = binder; checks = 0;
        // The other groups check each task as a window of its own (multi-resume): the
        // app's separate-windows setting. oneWindowPerApp checks the default.
        // Use the saved setting too: process-death tests genuinely retire the last
        // mode owner, so a cache-only override must not outlive that package lifetime.
        boolean saved = com.gesher.app.window.AppWindows.saved(PKG);
        com.gesher.app.window.AppWindows.save(PKG, true);
        separateWindows(PKG, true);
        try {
            return runSelected(selected);
        } finally {
            com.gesher.app.window.AppWindows.save(PKG, saved);
            separateWindows(PKG, null);
        }
    }

    private static int runSelected(String selected) throws Exception {
        if (selected.equals("all") || selected.equals("history")) { fullStack(); acceptedHistoryLifetimes(); disabledDeferredHistory(); }
        if (selected.equals("all") || selected.equals("validation")) invalidBatch();
        if (selected.equals("all") || selected.equals("tasks")) {
            taskFlags(); singleInstanceTaskIsolation(); reorderedUriOwner();
            abandonedUriOwners(); processDeathUriOwners(); forceStopTransientUris();
        }
        if (selected.equals("all") || selected.equals("ordinary")) {
            ordinaryTaskReuse(); ordinaryWaitReuse(); ordinaryClearTop(); ordinaryRootAndMultipleTasks(); ordinaryAffinityOwner(); launcherResetTask();
            launcherClearTaskOnLaunch(); launcherClearIncomingAffinity(); launcherResetDocumentSuffix();
            ordinaryNewTaskResult(); ordinarySingletonResult(); ordinarySingleInstanceSource();
            ordinaryRenderingFlags(); ordinaryDocumentResult();
            ordinaryReuseAdmission(); ordinaryAuthenticatorCompletion();
        }
        if (selected.equals("all") || selected.equals("recents")) {
            appTaskRecents(); appTaskLaunchFlags(); appTaskForeground(); appTaskObsoleteForeground(); appTaskLaunchAdmission();
        }
        if (selected.equals("all") || selected.equals("attach")) attachAndReentry();
        if (selected.equals("all") || selected.equals("visibility")) visibilityAndRemoval();
        if (selected.equals("all") || selected.equals("appwindow")) oneWindowPerApp();
        if (selected.equals("all") || selected.equals("permissions")) permissions();
        if (selected.equals("all") || selected.equals("review")) {
            legacyReviewSlowLaunch(); legacyReviewCancellation(); legacyReviewGenerations();
            legacyReviewBatch(); legacyReviewForwardedResult(); legacyReviewRevokedPermission();
            legacyReviewAcceptedCallerExit(); legacyReviewStandalone(); legacyReviewHostReceipt();
        }
        if (selected.equals("all") || selected.equals("review") || selected.equals("componentreview")) {
            legacyReviewComponentGuards();
        }
        if (selected.equals("all") || selected.equals("pending")) pendingStacks();
        if (selected.equals("all") || selected.equals("back")) {
            backOnTaskRoot(); restoreTaskWhilePausing(); noHistoryOnOpaqueCover();
        }
        if (selected.equals("all") || selected.equals("windowclose")) {
            closeMinimizedAppTasks(); conditionalCloseOwnership(); conditionalCloseProtocol();
        }
        if (selected.equals("all") || selected.equals("windowmode")) packageWindowModeLifetime();
        return checks;
    }
    public static void main(String[] args) throws Exception {
        int total = run(true, args.length == 0 ? "all" : args[0]);
        System.out.println("TaskStackContractTest all passed: " + total
                + " checks; lazy history, Back, task flags, attachment, permissions and public PendingIntent");
    }
}
