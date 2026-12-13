/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.app.Activity;
import android.app.IActivityTaskManager;
import android.app.IApplicationThread;
import android.app.IServiceConnection;
import android.app.Service;
import android.app.ServiceStartArgs;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ParceledListSlice;
import android.content.pm.ServiceInfo;
import android.content.res.CompatibilityInfo;
import android.os.Binder;
import android.os.IBinder;
import com.android.internal.pm.parsing.pkg.PackageImpl;
import com.android.internal.pm.pkg.component.ParsedActivityImpl;
import com.android.internal.pm.pkg.component.ParsedServiceImpl;
import com.gesher.server.ApkPackage;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collection;
import java.util.List;
import java.util.Map;
import sun.misc.Unsafe;

/**
 * Actual ActiveServices and ActivityTaskManagerService task-removal contracts (#798):
 * ActiveServices.cleanUpServices sends onTaskRemoved to started services, stops
 * stopWithTask services, leaves bound-only services and other packages alone, and keeps
 * the last start's stickiness and redelivery record. Fake application threads; no APK code runs.
 */
public final class TaskRemovedServicesContractTest {
    private static final String OWNER = "fixture.taskremoved.owner";
    private static final String OTHER = "fixture.taskremoved.other";
    private static final int OWNER_PID = 884311, OWNER_UID = 12631;
    private static final int OTHER_PID = 884312, OTHER_UID = 12632;
    private static final ComponentName PLAYER = new ComponentName(OWNER, OWNER + ".PlayerService");
    private static final ComponentName WITH_TASK = new ComponentName(OWNER, OWNER + ".StopWithTaskService");
    private static final ComponentName BOUND = new ComponentName(OWNER, OWNER + ".BoundService");
    private static final ComponentName FOREIGN = new ComponentName(OTHER, OTHER + ".PlayerService");
    private static final ComponentName ROOT = new ComponentName(OWNER, OWNER + ".MainActivity");
    private static final Unsafe UNSAFE;
    private static int checks;
    static {
        try {
            Field field = Unsafe.class.getDeclaredField("theUnsafe"); field.setAccessible(true);
            UNSAFE = (Unsafe) field.get(null);
        } catch (ReflectiveOperationException failure) { throw new ExceptionInInitializerError(failure); }
    }

    private static void check(boolean okay, String reason) {
        if (!okay) throw new AssertionError(reason);
        checks++;
    }
    private static Class<?> type(String name) throws Exception { return Class.forName("com.gesher.server." + name); }
    private static Field field(Class<?> type, String name) throws Exception {
        Field result = type.getDeclaredField(name); result.setAccessible(true); return result;
    }
    private static Object get(Object object, String name) throws Exception { return field(object.getClass(), name).get(object); }
    private static void set(Object object, String name, Object value) throws Exception { field(object.getClass(), name).set(object, value); }
    private static Method method(Class<?> type, String name, Class<?>... parameters) throws Exception {
        Method result = type.getDeclaredMethod(name, parameters); result.setAccessible(true); return result;
    }
    private static Object invoke(Method method, Object target, Object... arguments) throws Exception {
        try { return method.invoke(target, arguments); }
        catch (InvocationTargetException failure) { return rethrow(failure.getCause()); }
    }
    private static Object construct(Class<?> type, Class<?>[] parameters, Object... arguments) throws Exception {
        Constructor<?> constructor = type.getDeclaredConstructor(parameters); constructor.setAccessible(true);
        try { return constructor.newInstance(arguments); }
        catch (InvocationTargetException failure) { return rethrow(failure.getCause()); }
    }
    private static Object rethrow(Throwable failure) throws Exception {
        if (failure instanceof Error error) throw error;
        if (failure instanceof Exception exception) throw exception;
        throw new AssertionError(failure);
    }

    private static ParsedServiceImpl service(String pkg, ComponentName name, int flags) {
        ParsedServiceImpl service = new ParsedServiceImpl();
        service.setPackageName(pkg); service.setName(name.getClassName());
        service.setEnabled(true); service.setExported(true); service.setProcessName(pkg);
        service.setFlags(flags);
        return service;
    }

    private static ApkPackage code(String pkg, int uid, ParsedServiceImpl... services) throws Exception {
        PackageImpl parsed = (PackageImpl) PackageImpl.forTesting(pkg, "/fixture/taskremoved/" + pkg + ".apk");
        parsed.setEnabled(true); parsed.setTargetSdkVersion(36);
        ParsedActivityImpl activity = new ParsedActivityImpl();
        activity.setPackageName(pkg); activity.setName(pkg + ".MainActivity");
        activity.setTaskAffinity(pkg); activity.setEnabled(true); activity.setExported(true);
        parsed.addActivity(activity);
        for (ParsedServiceImpl service : services) parsed.addService(service);
        parsed.hideAsFinal();
        ApkPackage code = (ApkPackage) UNSAFE.allocateInstance(ApkPackage.class);
        set(code, "packageName", pkg); set(code, "parsed", parsed); set(code, "mUid", uid);
        set(code, "apkPath", "/fixture/taskremoved/" + pkg + ".apk");
        set(code, "mDataDir", "/fixture/taskremoved/data/" + pkg);
        set(code, "sharedLibraries", field(type("SharedLibraryGraph"), "EMPTY").get(null));
        // Constructed package-manager metadata only, as TaskStackContractTest's fixtures.
        set(code, "mSigningIdentityChecked", true);
        set(code, "mVerifiedSignatures", new android.content.pm.Signature[]{
                new android.content.pm.Signature(new byte[]{(byte) uid})});
        return code;
    }

    private interface Runnable0 { void run() throws Exception; }

    private static final class Delivery {
        final IBinder token; final ServiceStartArgs args;
        Delivery(IBinder token, ServiceStartArgs args) { this.token = token; this.args = args; }
    }

    private static final class AppThread extends IApplicationThread.Default {
        final IBinder binder = new Binder();
        final Map<IBinder, ServiceInfo> created = new java.util.HashMap<>();
        final List<Delivery> deliveries = new ArrayList<>();
        final List<IBinder> stops = new ArrayList<>();
        @Override public IBinder asBinder() { return binder; }
        @Override public synchronized void scheduleCreateService(IBinder token, ServiceInfo info,
                CompatibilityInfo compatibility, int processState) { created.put(token, info); }
        @Override public synchronized void scheduleServiceArgs(IBinder token, ParceledListSlice starts) {
            for (Object start : starts.getList()) deliveries.add(new Delivery(token, (ServiceStartArgs) start));
        }
        @Override public void scheduleBindService(IBinder token, IBinder bindToken, Intent intent,
                boolean rebind, int processState, long sequence) { }
        @Override public synchronized void scheduleStopService(IBinder token) { stops.add(token); }
        @Override public void scheduleExit() { }

        synchronized IBinder token(ComponentName name) {
            for (Map.Entry<IBinder, ServiceInfo> entry : created.entrySet()) {
                if (entry.getValue().name.equals(name.getClassName())
                        && entry.getValue().packageName.equals(name.getPackageName())) return entry.getKey();
            }
            return null;
        }
        synchronized List<Delivery> deliveries(IBinder token, boolean taskRemoved) {
            List<Delivery> result = new ArrayList<>();
            for (Delivery delivery : deliveries) {
                if (delivery.token == token && delivery.args.taskRemoved == taskRemoved) result.add(delivery);
            }
            return result;
        }
        synchronized boolean stopped(IBinder token) { return stops.contains(token); }
    }

    private static final class Harness {
        final Object atm, am, services;
        final AppThread owner = new AppThread(), other = new AppThread();
        final Method start, done, cleanUp;
        final IActivityTaskManager api;

        @SuppressWarnings("unchecked")
        Harness() throws Exception {
            Class<?> pmType = type("PackageManagerService"), atmType = type("ActivityTaskManagerService");
            ApkPackage ownerCode = code(OWNER, OWNER_UID, service(OWNER, PLAYER, 0),
                    service(OWNER, WITH_TASK, ServiceInfo.FLAG_STOP_WITH_TASK), service(OWNER, BOUND, 0));
            ApkPackage otherCode = code(OTHER, OTHER_UID, service(OTHER, FOREIGN, 0));
            Object pm = construct(pmType, new Class<?>[]{Collection.class}, List.of(ownerCode, otherCode));
            atm = construct(atmType, new Class<?>[]{pmType}, pm);
            am = construct(type("ActivityManagerService"), new Class<?>[]{atmType, pmType,
                    type("NotificationManagerService")}, atm, pm, construct(type("NotificationManagerService"), new Class<?>[0]));
            services = get(am, "mServices");
            attach(OWNER, OWNER_PID, OWNER_UID, owner);
            attach(OTHER, OTHER_PID, OTHER_UID, other);
            Class<?> servicesType = type("ActiveServices");
            start = method(servicesType, "startService", IApplicationThread.class, Intent.class,
                    String.class, boolean.class, String.class);
            done = method(servicesType, "serviceDoneExecuting", IBinder.class, int.class, int.class, int.class);
            cleanUp = method(servicesType, "cleanUpServicesForRemovedTask", Intent.class);
            api = (IActivityTaskManager) atm;
        }

        void asOwner(Runnable0 action) throws Exception {
            long original = Binder.clearCallingIdentity();
            try {
                Binder.restoreCallingIdentity(((long) OWNER_UID << 32) | OWNER_PID);
                action.run();
            } finally { Binder.restoreCallingIdentity(original); }
        }

        /** Starts ROOT in a new task as the owner app; returns its live ActivityRecord. */
        Object launch() throws Exception {
            int[] status = new int[1];
            asOwner(() -> status[0] = api.startActivities(owner, OWNER, null,
                    new Intent[]{new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER)
                            .setComponent(ROOT).putExtra("task", "launched")
                            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)},
                    new String[1], null, null, 0));
            check(status[0] >= 0, "Activity fixture did not start: " + status[0]);
            for (Object record : (List<?>) get(atm, "mActivities")) {
                android.content.pm.ActivityInfo info = (android.content.pm.ActivityInfo) get(record, "info");
                if (ROOT.getClassName().equals(info.name) && !(Boolean) get(record, "finishing")) return record;
            }
            throw new AssertionError("Started activity has no live record");
        }

        /** IActivityClientController.finishActivity, as Activity.finish/finishAndRemoveTask send it. */
        boolean finish(Object record, int finishTask) throws Exception {
            boolean[] result = new boolean[1];
            IBinder token = (IBinder) get(record, "token");
            asOwner(() -> result[0] = api.getActivityClientController().finishActivity(token, 0, null, finishTask));
            return result[0];
        }

        @SuppressWarnings("unchecked")
        private void attach(String pkg, int pid, int uid, AppThread thread) throws Exception {
            Class<?> processType = type("ActivityTaskManagerService$ProcessRecord");
            Object process;
            long original = Binder.clearCallingIdentity();
            try {
                Binder.restoreCallingIdentity(((long) uid << 32) | pid);
                process = construct(processType, new Class<?>[]{atm.getClass(), int.class, IApplicationThread.class},
                        atm, pid, thread);
            } finally { Binder.restoreCallingIdentity(original); }
            set(process, "packageName", pkg); set(process, "processName", pkg); set(process, "ready", true);
            ((List<Object>) get(atm, "mProcesses")).add(process);
        }

        /** Starts the service and reports onStartCommand's result; returns its token. */
        IBinder start(AppThread thread, ComponentName name, String extra, int result) throws Exception {
            check(invoke(start, services, null, new Intent().setComponent(name).putExtra("start", extra),
                    null, false, name.getPackageName()) != null, "Service fixture did not resolve: " + name);
            await(() -> thread.token(name) != null
                    && !thread.deliveries(thread.token(name), false).isEmpty(),
                    "Service was not created and started: " + name);
            IBinder token = thread.token(name);
            List<Delivery> starts = thread.deliveries(token, false);
            invoke(done, services, token, 1, starts.get(starts.size() - 1).args.startId, result);
            return token;
        }

        Object record(ComponentName name) throws Exception {
            return ((Map<?, ?>) get(services, "mServices")).get(name);
        }
    }

    private static Intent base() {
        return new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER)
                .setComponent(ROOT).putExtra("task", "base");
    }

    private static void await(java.util.function.BooleanSupplier condition, String reason) throws Exception {
        long deadline = System.nanoTime() + 5_000_000_000L;
        while (!condition.getAsBoolean()) {
            if (System.nanoTime() > deadline) throw new AssertionError(reason);
            Thread.sleep(10);
        }
        checks++;
    }

    public static int contracts() throws Exception {
        checks = 0;
        Harness h = new Harness();
        IBinder player = h.start(h.owner, PLAYER, "play", Service.START_REDELIVER_INTENT);
        IBinder withTask = h.start(h.owner, WITH_TASK, "sync", Service.START_STICKY);
        IBinder foreign = h.start(h.other, FOREIGN, "foreign", Service.START_STICKY);
        IServiceConnection connection = new IServiceConnection.Default() {
            final IBinder binder = new Binder();
            @Override public IBinder asBinder() { return binder; }
        };
        int bound = (int) invoke(method(type("ActiveServices"), "bindService", IApplicationThread.class,
                Intent.class, String.class, IServiceConnection.class, long.class, String.class),
                h.services, null, new Intent().setComponent(BOUND), null, connection,
                (long) Context.BIND_AUTO_CREATE, OWNER);
        check(bound == 1, "Bound-only fixture did not bind");
        await(() -> h.owner.token(BOUND) != null, "Bound-only service was not created");
        IBinder boundToken = h.owner.token(BOUND);
        Object playerRecord = h.record(PLAYER);
        int lastStart = field(playerRecord.getClass(), "lastStartId").getInt(playerRecord);

        invoke(h.cleanUp, h.services, base());
        await(() -> !h.owner.deliveries(player, true).isEmpty() && h.owner.stopped(withTask),
                "Task removal did not reach the started services");

        List<Delivery> removed = h.owner.deliveries(player, true);
        check(removed.size() == 1, "Started service did not get exactly one onTaskRemoved");
        ServiceStartArgs args = removed.get(0).args;
        check(args.startId == lastStart && args.flags == 0,
                "onTaskRemoved did not reuse the last start id without start flags");
        check(args.args != null && ROOT.equals(args.args.getComponent())
                        && "base".equals(args.args.getStringExtra("task"))
                        && Intent.ACTION_MAIN.equals(args.args.getAction()),
                "onTaskRemoved did not carry the removed task's base intent");
        check(!h.owner.stopped(player), "A started service without stopWithTask was stopped");
        check(h.owner.stopped(withTask), "A stopWithTask service was not stopped with its task");
        check(h.owner.deliveries(withTask, true).isEmpty(), "A stopWithTask service got onTaskRemoved too");
        check(h.owner.deliveries(boundToken, true).isEmpty() && !h.owner.stopped(boundToken),
                "A bound-only service was told or stopped");
        check(((List<?>) get(h.record(BOUND), "pendingStarts")).isEmpty(),
                "A bound-only service kept an onTaskRemoved for a later start");
        check(h.other.deliveries(foreign, true).isEmpty() && !h.other.stopped(foreign),
                "Another package's service was told or stopped");

        // ActivityThread reports START_TASK_REMOVED_COMPLETE for the same start id.
        invoke(h.done, h.services, player, 1, args.startId, Service.START_TASK_REMOVED_COMPLETE);
        check(field(playerRecord.getClass(), "startResult").getInt(playerRecord) == Service.START_REDELIVER_INTENT,
                "onTaskRemoved's completion replaced the last start's result");
        Map<?, ?> delivered = (Map<?, ?>) get(playerRecord, "deliveredStarts");
        Object kept = delivered.get(lastStart);
        ServiceStartArgs keptArgs = kept == null ? null : (ServiceStartArgs) get(kept, "args");
        check(keptArgs != null && !keptArgs.taskRemoved && keptArgs.args != null
                        && "play".equals(keptArgs.args.getStringExtra("start")),
                "onTaskRemoved replaced or dropped the last start's redelivery record");
        check(field(playerRecord.getClass(), "startRequested").getBoolean(playerRecord),
                "onTaskRemoved ended the started state");

        // Not started (or no component): nothing is told.
        invoke(h.cleanUp, h.services, new Intent(Intent.ACTION_MAIN));
        check(h.owner.deliveries(player, true).size() == 1, "A base intent without a component told services");

        // The task service posts the cleanup off its monitors, as cleanUpRemovedTask does.
        Method post = method(h.atm.getClass(), "cleanUpServicesForRemovedTask", Intent.class);
        invoke(post, h.atm, base());
        await(() -> h.owner.deliveries(player, true).size() == 2,
                "The task service did not post onTaskRemoved for a removed task");
        invoke(post, h.atm, (Object) null);  // A task without a record tells nothing and does not throw.

        // The real removal paths (#798). Back on a task's root is not a removal.
        int told = h.owner.deliveries(player, true).size();
        Object root = h.launch();
        check(h.finish(root, 0 /* DONT_FINISH_TASK */), "Back on the task root was rejected");
        Thread.sleep(300);
        check(h.owner.deliveries(player, true).size() == told, "Back on a task's root told services of a removal");
        // The window's X: Activity.finishAndRemoveTask on the window's activity.
        root = h.launch();
        check(h.finish(root, Activity.FINISH_TASK_WITH_ROOT_ACTIVITY), "finishAndRemoveTask was rejected");
        final int afterX = told + 1;
        await(() -> h.owner.deliveries(player, true).size() == afterX,
                "Activity.finishAndRemoveTask (the window's X) did not tell the started service");
        List<Delivery> fromX = h.owner.deliveries(player, true);
        Intent removedBase = fromX.get(fromX.size() - 1).args.args;
        check(removedBase != null && ROOT.equals(removedBase.getComponent())
                        && "launched".equals(removedBase.getStringExtra("task")),
                "The window's X did not carry its task's base intent");
        check(!h.owner.stopped(player), "The window's X stopped a started service without stopWithTask");
        // A second X on the same, already removed task is not another removal.
        try { h.finish(root, Activity.FINISH_TASK_WITH_ROOT_ACTIVITY); }
        catch (RuntimeException alreadyRetired) { /* a retired token may be refused */ }
        Thread.sleep(300);
        check(h.owner.deliveries(player, true).size() == afterX, "A task removed twice told its services twice");
        // AppTask.finishAndRemoveTask / IActivityTaskManager.removeTask.
        root = h.launch();
        check(h.api.removeTask((Integer) get(root, "taskId")), "removeTask was rejected");
        await(() -> h.owner.deliveries(player, true).size() == afterX + 1,
                "removeTask did not tell the started service");
        System.out.println("Task removal service contracts passed: " + checks
                + " checks; onTaskRemoved, stopWithTask, bound-only, other package, stickiness and redelivery");
        return checks;
    }

    public static void main(String[] args) throws Exception {
        contracts();
    }
}
