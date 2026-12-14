/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.app.ActivityManager;
import android.app.IApplicationThread;
import android.app.IServiceConnection;
import android.app.Notification;
import android.app.RemoteServiceException.ForegroundServiceDidNotStartInTimeException;
import android.app.Service;
import android.app.ServiceStartArgs;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ParceledListSlice;
import android.content.pm.ResolveInfo;
import android.content.pm.ServiceInfo;
import android.content.res.CompatibilityInfo;
import android.net.Uri;
import android.os.Binder;
import android.os.Build;
import android.os.IBinder;
import android.os.RemoteException;
import android.os.SystemClock;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.ScheduledThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;
import java.util.function.Predicate;

/**
 * ActiveServices, lite: started and bound services, in the app processes
 * {@link ActivityTaskManagerService} keeps.
 *
 * <ul>
 * <li>{@code startService}: the service is created in its package's process
 *     ({@code scheduleCreateService} → onCreate) if it is not, then gets the start
 *     ({@code scheduleServiceArgs} → onStartCommand, start ids from 1).
 * <li>{@code stopService}, {@code stopSelf} ({@code stopServiceToken}, for the last start
 *     id or any): no longer started; destroyed ({@code scheduleStopService} → onDestroy)
 *     unless a connection with BIND_AUTO_CREATE keeps it.
 * <li>{@code bindService}: a binding per distinct intent (Intent.FilterComparison); the
 *     first connection asks the service for its Binder ({@code scheduleBindService} →
 *     onBind → {@code publishService}), which every connection gets
 *     ({@code IServiceConnection.connected}); the Binder crosses binder as any object, so
 *     in the service's own process the client gets the very object onBind returned.
 * <li>{@code unbindService}: once a binding has no connection left,
 *     {@code scheduleUnbindService} → onUnbind; then the service is destroyed if nothing
 *     else keeps it.
 * <li>A removed task (the window's X, {@code finishAndRemoveTask}):
 *     {@link #cleanUpServicesForRemovedTask}, as ActiveServices.cleanUpServices.
 * <li>{@code startForeground}: {@code setServiceForeground} posts the notification to the
 *     notification manager ({@link NotificationManagerService}) after checking the declared
 *     types and foreground-service manifest permissions. A foreground start also has
 *     a deadline to call startForeground; each later foreground start owes, and arms,
 *     its own deadline. Known gaps against Android: a missed deadline crashes the app
 *     directly, without Android's preceding ANR stage, and there is no exemption for a
 *     process under a debugger, because Gesher does not track debugger attachment.
 * </ul>
 *
 * <p>Unexpected process death restarts sticky/redelivery services and live auto-create
 * bindings. An intentional exit/force-stop cancels recovery ({@link #processDied}).
 */
final class ActiveServices {
    private static final long FOREGROUND_START_TIMEOUT_MS = 30_000;

    private final ActivityTaskManagerService mAtm;
    private final PackageManagerService mPm;
    private final NotificationManagerService mNotifications;
    private final CallerIdentity mCallers;
    private Runnable mBeforeSenderAuthentication; // Server-local direct-caller race fixture.

    private static final class Sender {
        final String packageName;
        final boolean system;
        final BooleanSupplier lifetime;
        final BooleanSupplier acceptance;
        final ActivityTaskManagerService.ProcessRecord process;
        Sender(String packageName, boolean system, BooleanSupplier lifetime) {
            this(packageName, system, lifetime, lifetime);
        }
        Sender(String packageName, boolean system, BooleanSupplier lifetime, BooleanSupplier acceptance) {
            this(packageName, system, lifetime, acceptance, null);
        }
        Sender(String packageName, boolean system, BooleanSupplier lifetime, BooleanSupplier acceptance,
                ActivityTaskManagerService.ProcessRecord process) {
            this.packageName = packageName; this.system = system; this.lifetime = lifetime;
            this.acceptance = acceptance; this.process = process;
        }
    }

    private static final class PendingStart {
        final ServiceStartArgs args;
        final BooleanSupplier lifetime;
        List<UriGrants.Grant> grants = java.util.Collections.emptyList();
        PendingStart(ServiceStartArgs args, BooleanSupplier lifetime) {
            this.args = args; this.lifetime = lifetime;
        }
    }

    /** A promotion timer belongs to one attachment of one service. */
    private static final class ForegroundStartDeadline {
        final ActivityTaskManagerService.ProcessRecord app;
        ScheduledFuture<?> future;

        ForegroundStartDeadline(ActivityTaskManagerService.ProcessRecord app) {
            this.app = app;
        }
    }

    /** A service: ServiceRecord. */
    private static final class ServiceRecord extends Binder {
        final ServiceInfo info;
        final ComponentName name;
        final ApkPackage owner;
        ActivityTaskManagerService.ProcessRecord app;
        boolean created;
        boolean startRequested;
        int lastStartId;
        int foregroundId;
        int foregroundType;
        int foregroundCapabilities;
        boolean foregroundStartRequired;
        /**
         * A missed promotion deadline whose crash waits for teardown because an
         * auto-create binding kept the instance alive. A later start does not cancel it.
         */
        boolean foregroundStartFailureOwed;
        ForegroundStartDeadline foregroundStartDeadline;
        boolean whileInUseAtStart;
        String foregroundChannelId;
        int startResult = Service.START_STICKY_COMPATIBILITY;
        Intent lastStartIntent;
        BooleanSupplier startLifetime = () -> true;
        long createdAt;
        int restartAttempts;
        ScheduledFuture<?> restart;
        final List<PendingStart> pendingStarts = new ArrayList<>();
        final Map<Integer, IBinder> startGrantOwners = new HashMap<>();
        final Map<Integer, PendingStart> deliveredStarts = new LinkedHashMap<>();
        final Map<Intent.FilterComparison, IntentBindRecord> bindings = new LinkedHashMap<>();
        final ArrayDeque<BindingCall> bindingCalls = new ArrayDeque<>();
        final ArrayDeque<IntentBindRecord> pendingUnbinds = new ArrayDeque<>();
        long bindingGeneration;
        boolean dispatchingBindings;
        boolean bringingUp;
        final List<IntentBindRecord> teardownBindings = new ArrayList<>();
        boolean disabled;
        boolean stopped;
        boolean preserveProcessOnStop;

        ServiceRecord(ServiceInfo info, ApkPackage owner) {
            super("ServiceRecord " + info.name);
            this.info = info;
            this.name = new ComponentName(info.packageName, info.name);
            this.owner = owner;
        }

        boolean hasAutoCreateConnections() {
            for (IntentBindRecord b : bindings.values()) {
                for (ConnectionRecord c : b.connections) {
                    if ((c.flags & Context.BIND_AUTO_CREATE) != 0 && c.lifetime.getAsBoolean()) return true;
                }
            }
            return false;
        }

        boolean hasPendingReviews() {
            for (IntentBindRecord b : bindings.values()) {
                for (ConnectionRecord c : b.connections) {
                    if (c.reviewPending && c.lifetime.getAsBoolean()) return true;
                }
            }
            return false;
        }

        @Override
        public String toString() {
            return name.flattenToShortString();
        }
    }

    /** A binding of a service with one intent: IntentBindRecord. */
    private static final class IntentBindRecord extends Binder {
        final ServiceRecord service;
        final Intent intent;
        final List<ConnectionRecord> connections = new ArrayList<>();
        boolean requested;   // scheduleBindService sent
        boolean received;    // publishService came
        boolean hasBound;    // onBind/onRebind has not yet been paired with onUnbind
        boolean boundDispatched;
        boolean doRebind;    // the last onUnbind returned true
        boolean unbindPending;
        IBinder binder;

        IntentBindRecord(ServiceRecord service, Intent intent) {
            super("IntentBindRecord " + service.info.name);
            this.service = service;
            this.intent = intent;
        }
    }

    /** Ordered application calls, submitted without holding the service monitor. */
    private static final class BindingCall {
        final IntentBindRecord binding;
        final IApplicationThread thread;
        final long generation;
        final boolean unbind, rebind;
        final long sequence;

        BindingCall(IntentBindRecord binding, IApplicationThread thread, long generation,
                boolean unbind, boolean rebind, long sequence) {
            this.binding = binding; this.thread = thread; this.generation = generation;
            this.unbind = unbind; this.rebind = rebind; this.sequence = sequence;
        }
    }

    /** A client's connection: ConnectionRecord. */
    private static final class ConnectionRecord {
        final IntentBindRecord binding;
        final IServiceConnection conn;
        final long flags;
        final IBinder caller;
        final int callerPid;
        final BooleanSupplier lifetime;
        final ActivityTaskManagerService.ProcessRecord client;
        final ApkPackage clientCode;
        final boolean systemClient;
        boolean reviewPending;

        ConnectionRecord(IntentBindRecord binding, IServiceConnection conn, long flags,
                IApplicationThread caller, BooleanSupplier lifetime,
                ActivityTaskManagerService.ProcessRecord client) {
            this.binding = binding;
            this.conn = conn;
            this.flags = flags;
            this.caller = caller == null ? null : caller.asBinder();
            this.callerPid = Binder.getCallingPid();
            this.lifetime = lifetime;
            this.client = client;
            this.clientCode = client == null ? null : client.packageCode;
            this.systemClient = caller == null && Binder.getCallingPid() == android.os.Process.myPid()
                    && Binder.getCallingUid() == android.os.Process.SYSTEM_UID;
        }
    }

    // Guarded by this.
    private final Map<ComponentName, ServiceRecord> mServices = new HashMap<>();
    private final Map<IBinder, List<ConnectionRecord>> mConnections = new HashMap<>();
    private volatile ShortcutProcessState.Snapshot mShortcutSnapshot = ShortcutProcessState.Snapshot.EMPTY;
    private long mBindSeq;
    private final ScheduledExecutorService mRestarts = Executors.newSingleThreadScheduledExecutor(r -> {
        Thread thread = new Thread(r, "service-restarts");
        thread.setDaemon(true);
        return thread;
    });

    private final ScheduledThreadPoolExecutor mForegroundStarts = new ScheduledThreadPoolExecutor(1, r -> {
        Thread thread = new Thread(r, "foreground-service-starts");
        thread.setDaemon(true);
        return thread;
    });

    ActiveServices(ActivityTaskManagerService atm, PackageManagerService pm,
            NotificationManagerService notifications) {
        mAtm = atm;
        mPm = pm;
        mNotifications = notifications;
        mCallers = new CallerIdentity(pm, atm);
        mForegroundStarts.setRemoveOnCancelPolicy(true);
    }

    private Sender sender(IApplicationThread thread, String claimed, boolean requireThread) {
        return sender(thread, claimed, requireThread, () -> true);
    }

    private Sender sender(IApplicationThread thread, String claimed, boolean requireThread,
            BooleanSupplier delegatedLifetime) {
        final int pid = Binder.getCallingPid(), uid = Binder.getCallingUid();
        final ActivityTaskManagerService.ProcessRecord app;
        final String originalName;
        final ApkPackage originalCode;
        synchronized (mAtm) {
            app = mAtm.callerProcess(pid);
            originalName = app == null ? claimed : app.packageName;
            originalCode = mPm.get(originalName);
        }
        Runnable beforeAuthentication = mBeforeSenderAuthentication;
        if (beforeAuthentication != null) beforeAuthentication.run();
        if (mCallers.isSystem()) {
            ApkPackage owner = claimed == null ? null : mPm.get(claimed);
            if (owner != null) {
                BooleanSupplier lifetime = () -> delegatedLifetime.getAsBoolean()
                        && mPm.get(owner.packageName) == owner && !mPm.isRemovalPending(owner.packageName);
                // Standalone applications use the local trusted-call path too.
                // A claimed package alone cannot create a process dependency.
                boolean actualClient = app != null && app.uid == uid && owner.uid() == uid
                        && app.packageCode == owner && thread != null && app.thread != null
                        && thread.asBinder().equals(app.thread.asBinder()) && mAtm.callerProcess(pid) == app;
                return new Sender(owner.packageName, false, lifetime, lifetime, actualClient ? app : null);
            }
            if (claimed != null && !"android".equals(claimed)) {
                throw new SecurityException("Unknown service caller package");
            }
            return new Sender("android", true, () -> delegatedLifetime.getAsBoolean()
                    && !mPm.isRemovalPending("android"));
        }
        String actual = mCallers.callerPackage();
        if (claimed != null && !actual.equals(claimed)) {
            throw new SecurityException("Caller cannot act for another service package");
        }
        if (app == null || !actual.equals(originalName) || app.uid != uid
                || originalCode == null || originalCode.uid() != uid || (requireThread && thread == null)
                || (thread != null && !thread.asBinder().equals(app.thread.asBinder()))) {
            throw new SecurityException("Service call requires the caller's application thread");
        }
        BooleanSupplier lifetime = () -> delegatedLifetime.getAsBoolean()
                && mPm.get(actual) == originalCode && !mPm.isRemovalPending(actual);
        // The original process must authorize publication. Accepted service work
        // belongs to the package incarnation and survives an ordinary caller exit.
        BooleanSupplier acceptance = () -> lifetime.getAsBoolean()
                && mAtm.callerProcess(pid) == app && !app.exiting;
        if (!acceptance.getAsBoolean()) throw new SecurityException("Service caller retired during authentication");
        return new Sender(actual, false, lifetime, acceptance, app);
    }

    private void enforceAccess(ServiceInfo info, Sender sender) {
        if (sender.system || info.packageName.equals(sender.packageName)) return;
        if (!info.exported) throw new SecurityException("Service is not exported");
        if (info.permission != null && !info.permission.isEmpty()
                && mPm.permissions().checkPermission(sender.packageName, info.permission)
                        != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("Service requires " + info.permission);
        }
    }

    private void requireServiceOwner(ServiceRecord service) {
        if (mCallers.isSystem()) return;
        String actual = mCallers.callerPackage();
        if (!service.info.packageName.equals(actual) || service.app == null
                || service.app.pid != Binder.getCallingPid()) {
            throw new SecurityException("Service token belongs to another application");
        }
    }

    private ServiceInfo resolve(Intent service, String resolvedType) {
        List<ResolveInfo> all = mPm.services(service, resolvedType,
                PackageManager.GET_META_DATA | PackageManager.GET_SHARED_LIBRARY_FILES);
        return all.isEmpty() ? null : all.get(0).serviceInfo;
    }

    private ServiceRecord record(ServiceInfo info, ApkPackage owner) {
        ComponentName name = new ComponentName(info.packageName, info.name);
        ServiceRecord r = mServices.get(name);
        if (r == null || r.owner != owner || r.disabled) {
            if (r != null) completeForegroundStartLocked(r);
            r = new ServiceRecord(info, owner);
            mServices.put(name, r);
        }
        return r;
    }

    private ServiceRecord byToken(IBinder token) {
        return token instanceof ServiceRecord && mServices.containsValue(token)
                ? (ServiceRecord) token : null;
    }

    // --- IActivityManager ------------------------------------------------------------

    ComponentName startService(IApplicationThread caller, Intent service, String resolvedType,
            boolean requireForeground, String callingPackage) {
        return startService(caller, service, resolvedType, requireForeground, callingPackage, () -> true);
    }

    ComponentName startService(IApplicationThread caller, Intent service, String resolvedType,
            boolean requireForeground, String callingPackage, BooleanSupplier lifetime) {
        if (!lifetime.getAsBoolean()) return null;
        Sender sender = sender(caller, callingPackage, true, lifetime);
        ServiceInfo info;
        ApkPackage target;
        synchronized (mPm) {
            info = resolve(service, resolvedType);
            target = info == null ? null : mPm.get(info.packageName);
        }
        if (info == null) {
            SystemServer.log("startService: nothing handles " + service);
            return null;
        }
        enforceAccess(info, sender);
        Intent request = new Intent(service);
        ApkPackage grantSender = sender.system ? null : mPm.get(sender.packageName);
        if (!sender.system && grantSender == null) throw new SecurityException("Retired service caller");
        int grantUid = sender.system ? android.os.Process.SYSTEM_UID : grantSender.uid();
        AppOpsService.UidState callerState = mAtm.appOpsUidStates().get(grantUid);
        boolean whileInUseAtStart = sender.system || callerState != null
                && callerState.state() <= android.app.AppOpsManager.UID_STATE_TOP;
        if (!sender.acceptance.getAsBoolean() || !targetCurrent(target, info)) return null;
        if (mPm.permissions().isReviewRequired(target)) {
            mAtm.requestComponentPermissionReview(target,
                    mAtm.componentReviewForeground(grantUid, sender.system),
                    () -> sender.lifetime.getAsBoolean() && targetCurrent(target, info),
                    () -> startServiceAuthorized(sender, sender.lifetime, target, info, request,
                            requireForeground, grantUid, whileInUseAtStart), () -> {});
            return null;
        }
        return startServiceAuthorized(sender, sender.acceptance, target, info, request,
                requireForeground, grantUid, whileInUseAtStart);
    }

    private boolean targetCurrent(ApkPackage target, ServiceInfo info) {
        return target != null && mPm.get(info.packageName) == target
                && !mPm.isRemovalPending(info.packageName)
                && target.componentEnabled(info.name, ApkPackage.ComponentKind.SERVICE);
    }

    /** The original authenticated sender owns a deferred start, including URI authority. */
    private ComponentName startServiceAuthorized(Sender sender, BooleanSupplier admission,
            ApkPackage target, ServiceInfo info, Intent service, boolean requireForeground,
            int grantUid, boolean whileInUseAtStart) {
        if (!admission.getAsBoolean() || !targetCurrent(target, info)
                || mPm.permissions().isReviewRequired(target)) return null;
        enforceAccess(info, sender);
        UriGrants uriGrants = mAtm.uriGrants();
        List<UriGrants.Grant> prepared = uriGrants == null ? java.util.Collections.emptyList()
                : uriGrants.prepareIntent(grantUid, info.packageName, service);
        ServiceRecord r;
        synchronized (this) {
            if (!admission.getAsBoolean() || !targetCurrent(target, info)
                    || mPm.permissions().isReviewRequired(target)) return null;
            r = record(info, target);
            r.startRequested = true;
            // Each startForegroundService() owes its own startForeground(); a missed
            // earlier deadline does not prevent a later start from being promoted.
            if (requireForeground && target.parsed.getTargetSdkVersion() >= Build.VERSION_CODES.O
                    && r.foregroundId == 0) {
                r.foregroundStartRequired = true;
            } else {
                completeForegroundStartLocked(r);
            }
            r.whileInUseAtStart = whileInUseAtStart;
            r.lastStartIntent = new Intent(service);
            r.startLifetime = sender.lifetime;
            int startId = ++r.lastStartId;
            PendingStart pending = new PendingStart(new ServiceStartArgs(false /* taskRemoved */, startId,
                    0 /* flags */, new Intent(service)), sender.lifetime);
            pending.grants = prepared;
            r.pendingStarts.add(pending);
        }
        SystemServer.log("startService " + r + " from " + sender.packageName
                + (requireForeground ? " (foreground)" : ""));
        long identity = Binder.clearCallingIdentity();
        try { bringUp(r); } finally { Binder.restoreCallingIdentity(identity); }
        return r.name;
    }

    int stopService(IApplicationThread caller, Intent service, String resolvedType) {
        Sender sender = sender(caller, null, true);
        ServiceInfo info = resolve(service, resolvedType);
        if (info == null) return 0;
        enforceAccess(info, sender);
        ServiceRecord r;
        synchronized (this) {
            r = mServices.get(new ComponentName(info.packageName, info.name));
            if (r == null || !r.startRequested) return 0;
            r.startRequested = false;
            r.pendingStarts.clear();
        }
        SystemServer.log("stopService " + r);
        maybeBringDown(r);
        return 1;
    }

    boolean stopServiceToken(ComponentName className, IBinder token, int startId) {
        ServiceRecord r;
        synchronized (this) {
            r = byToken(token);
            if (r == null) return false;
            requireServiceOwner(r);
            // stopSelf(startId) stops only if no later start came.
            if (startId >= 0) clearStartGrants(r, startId);
            if (startId >= 0 && startId != r.lastStartId) return false;
            r.startRequested = false;
            r.pendingStarts.clear();
        }
        SystemServer.log("stopSelf " + r + (startId >= 0 ? " (start id " + startId + ")" : ""));
        maybeBringDown(r);
        return true;
    }

    /**
     * ActiveServices.cleanUpServices: a task whose base component belongs to this
     * package was removed (the window's X, {@code finishAndRemoveTask}). A started
     * service that declares {@code android:stopWithTask} is stopped as by
     * {@code stopService}; any other started service gets
     * {@code Service.onTaskRemoved(baseIntent)}, a task-removed start for its last start
     * id, now if its process runs, else when it next comes up. Services that are only
     * bound are not told, as on Android. Called off the task monitors.
     */
    void cleanUpServicesForRemovedTask(Intent baseIntent) {
        ComponentName component = baseIntent == null ? null : baseIntent.getComponent();
        if (component == null) return;
        String packageName = component.getPackageName();
        List<ServiceRecord> stopped = new ArrayList<>();
        List<ServiceRecord> notified = new ArrayList<>();
        synchronized (this) {
            for (ServiceRecord r : mServices.values()) {
                if (!packageName.equals(r.info.packageName)) continue;
                pruneRetired(r);
                if (!r.startRequested || !serviceCurrent(r)) continue;
                if ((r.info.flags & ServiceInfo.FLAG_STOP_WITH_TASK) != 0) {
                    r.startRequested = false;
                    r.pendingStarts.clear();
                    stopped.add(r);
                } else {
                    r.pendingStarts.add(new PendingStart(new ServiceStartArgs(true /* taskRemoved */,
                            r.lastStartId, 0 /* flags */, new Intent(baseIntent)), r.startLifetime));
                    if (r.app != null) notified.add(r);
                }
            }
        }
        for (ServiceRecord r : stopped) {
            SystemServer.log("stopping service " + r + ": remove task");
            maybeBringDown(r);
        }
        for (ServiceRecord r : notified) {
            SystemServer.log("onTaskRemoved " + r);
            long identity = Binder.clearCallingIdentity();
            try { bringUp(r); } finally { Binder.restoreCallingIdentity(identity); }
        }
    }

    int bindService(IApplicationThread caller, Intent service, String resolvedType,
            IServiceConnection connection, long flags, String callingPackage) {
        return bindService(caller, service, resolvedType, connection, flags, callingPackage, () -> true);
    }

    int bindService(IApplicationThread caller, Intent service, String resolvedType,
            IServiceConnection connection, long flags, String callingPackage, BooleanSupplier lifetime) {
        if (!lifetime.getAsBoolean()) return 0;
        Sender sender = sender(caller, callingPackage, true, lifetime);
        if (connection == null) throw new IllegalArgumentException("Missing service connection");
        ServiceInfo info;
        ApkPackage target;
        synchronized (mPm) {
            info = resolve(service, resolvedType);
            target = info == null ? null : mPm.get(info.packageName);
        }
        if (info == null) {
            SystemServer.log("bindService: nothing handles " + service);
            return 0;
        }
        enforceAccess(info, sender);
        ApkPackage senderCode = sender.system ? null : mPm.get(sender.packageName);
        if (!sender.system && senderCode == null) throw new SecurityException("Retired service caller");
        int senderUid = sender.system ? android.os.Process.SYSTEM_UID : senderCode.uid();
        boolean foreground = mAtm.componentReviewForeground(senderUid, sender.system);
        ServiceRecord r;
        IntentBindRecord b;
        ConnectionRecord connectionRecord;
        synchronized (this) {
            if (!sender.acceptance.getAsBoolean() || !targetCurrent(target, info)) return 0;
            boolean review = mPm.permissions().isReviewRequired(target);
            if (review && !foreground) return 0;
            r = record(info, target);
            Intent.FilterComparison key = new Intent.FilterComparison(new Intent(service));
            b = r.bindings.get(key);
            if (b == null) {
                b = new IntentBindRecord(r, key.getIntent());
                r.bindings.put(key, b);
            }
            ConnectionRecord c = new ConnectionRecord(b, connection, flags, caller, sender.lifetime, sender.process);
            c.reviewPending = review;
            connectionRecord = c;
            b.connections.add(c);
            mConnections.computeIfAbsent(connection.asBinder(), k -> new ArrayList<>()).add(c);
            // A new client: the idle reaper must not take this as an unused process.
            if (r.app != null) r.app.markActive(SystemClock.uptimeMillis());
            publishShortcutStateLocked();
        }
        mAtm.noteShortcutForeground(null, 0);
        SystemServer.log("bindService " + r + " from " + callingPackage + " (flags 0x"
                + Long.toHexString(flags) + ")");
        long identity = Binder.clearCallingIdentity();
        try {
            if (connectionRecord.reviewPending) {
                mAtm.requestComponentPermissionReview(target, foreground,
                        () -> connectionCurrent(connectionRecord),
                        () -> resumeBinding(connectionRecord, sender),
                        () -> cancelBinding(connectionRecord));
            } else {
                resumeBinding(connectionRecord, sender);
            }
        } finally { Binder.restoreCallingIdentity(identity); }
        return 1;
    }

    private synchronized boolean connectionCurrent(ConnectionRecord connection) {
        return connection.lifetime.getAsBoolean() && serviceCurrent(connection.binding.service)
                && mServices.get(connection.binding.service.name) == connection.binding.service
                && connection.binding.connections.contains(connection)
                && mConnections.getOrDefault(connection.conn.asBinder(), List.of()).contains(connection);
    }

    /** Resume the original binding, so unbind/cancellation during review stays effective. */
    private void resumeBinding(ConnectionRecord connection, Sender sender) {
        ServiceRecord r = connection.binding.service;
        IntentBindRecord b = connection.binding;
        boolean received;
        IBinder published;
        long generation;
        boolean ready;
        try {
            enforceAccess(r.info, sender);
        } catch (RuntimeException denied) {
            cancelBinding(connection);
            throw denied;
        }
        synchronized (this) {
            ready = connectionCurrent(connection) && serviceReviewed(r);
            if (ready) connection.reviewPending = false;
            received = b.received;
            published = b.binder;
            generation = r.bindingGeneration;
        }
        if (!ready) { cancelBinding(connection); return; }
        // A published null binder still completes onNullBinding after approval.
        if (received) {
            deliverPublishedBinding(connection, published, generation);
            synchronized (this) { requestBindingLocked(r, b, true); }
            drainBindingCalls(r);
        } else if ((connection.flags & Context.BIND_AUTO_CREATE) != 0 || r.created) {
            bringUp(r);
        }
    }

    private void cancelBinding(ConnectionRecord connection) {
        ServiceRecord r = connection.binding.service;
        synchronized (this) {
            if (!connection.binding.connections.remove(connection)) return;
            List<ConnectionRecord> owned = mConnections.get(connection.conn.asBinder());
            if (owned != null) {
                owned.remove(connection);
                if (owned.isEmpty()) mConnections.remove(connection.conn.asBinder());
            }
            connection.reviewPending = false;
            if (connection.binding.connections.isEmpty()) requestUnbindLocked(connection.binding);
            publishShortcutStateLocked();
        }
        mAtm.noteShortcutForeground(null, 0);
        connected(connection, null, true);
        drainBindingCalls(r);
        maybeBringDown(r);
    }

    void publishService(IBinder token, IBinder bindToken, IBinder service) {
        ServiceRecord r;
        long generation;
        List<ConnectionRecord> clients = new ArrayList<>();
        synchronized (this) {
            r = byToken(token);
            if (r == null || !(bindToken instanceof IntentBindRecord)) return;
            requireServiceOwner(r);
            IntentBindRecord b = (IntentBindRecord) bindToken;
            // An onBind result, including null, belongs to this process and
            // Intent binding until its cache is reset. onRebind has no result.
            if (b.service != r || b.received) return;
            b.binder = service;
            b.received = true;
            generation = r.bindingGeneration;
            clients.addAll(b.connections);
        }
        SystemServer.log("publishService " + r + ": "
                + (service != null ? service.getClass().getSimpleName() : "null") + " to "
                + clients.size() + " connection(s)");
        for (ConnectionRecord client : clients) deliverPublishedBinding(client, service, generation);
    }

    private void deliverPublishedBinding(ConnectionRecord connection, IBinder binder, long generation) {
        IntentBindRecord binding = connection.binding;
        ServiceRecord service = binding.service;
        synchronized (this) {
            // A prior callback can unbind another client or replace the service process.
            // Revalidate each ordinary publication, including a published null.
            List<ConnectionRecord> registered = mConnections.get(connection.conn.asBinder());
            if (service.bindingGeneration != generation || mServices.get(service.name) != service
                    || registered == null || !registered.contains(connection) || !serviceCurrent(service)) return;
        }
        connected(connection, binder);
    }

    private void connected(ConnectionRecord connection, IBinder service) {
        connected(connection, service, false);
    }

    private void connected(ConnectionRecord connection, IBinder service, boolean dead) {
        ServiceRecord r = connection.binding.service;
        if (!connection.lifetime.getAsBoolean() || !dead && connection.reviewPending) return;
        if (!dead && !serviceReviewed(r)) { cancelBinding(connection); return; }
        try {
            connection.conn.connected(r.name, service, null /* session */, dead);
        } catch (RemoteException e) {
            SystemServer.log("connected " + r + ": " + e);
        } catch (RuntimeException e) {
            if (!dead) throw e;
            SystemServer.log("disconnecting " + r + ": " + e);
        }
    }

    boolean unbindService(IServiceConnection connection) {
        List<ConnectionRecord> removed;
        List<ServiceRecord> services = new ArrayList<>();
        synchronized (this) {
            List<ConnectionRecord> existing = mConnections.get(connection.asBinder());
            if (existing != null && !mCallers.isSystem()) {
                mCallers.callerPackage();
                for (ConnectionRecord record : existing) {
                    if (record.callerPid != Binder.getCallingPid()) {
                        throw new SecurityException("Cannot unbind another application's connection");
                    }
                }
            }
            removed = mConnections.remove(connection.asBinder());
            if (removed == null) return false;
            for (ConnectionRecord c : removed) {
                IntentBindRecord b = c.binding;
                b.connections.remove(c);
                if (b.connections.isEmpty()) requestUnbindLocked(b);
                if (!services.contains(b.service)) services.add(b.service);
            }
            publishShortcutStateLocked();
        }
        mAtm.noteShortcutForeground(null, 0);
        for (ServiceRecord r : services) SystemServer.log("unbindService " + r);
        for (ServiceRecord r : services) drainBindingCalls(r);
        for (ServiceRecord r : services) maybeBringDown(r);
        return true;
    }

    void unbindFinished(IBinder token, IBinder bindToken) {
        ServiceRecord r;
        synchronized (this) {
            r = byToken(token);
            if (r == null || !(bindToken instanceof IntentBindRecord)) return;
            requireServiceOwner(r);
            IntentBindRecord b = (IntentBindRecord) bindToken;
            if (b.service != r || !b.unbindPending || !r.pendingUnbinds.remove(b)) return;
            b.unbindPending = false;
            b.doRebind = true;
            // A client may already have received the retained Binder while onUnbind
            // was still executing in the service process.
            requestBindingLocked(r, b, true);
        }
        drainBindingCalls(r);
    }

    void serviceDoneExecuting(IBinder token, int type, int startId, int res) {
        ServiceRecord r;
        synchronized (this) {
            r = token instanceof ServiceRecord ? (ServiceRecord) token : null;
            if (r != null) requireServiceOwner(r);
            // onTaskRemoved reuses the last start id but is not that start's result:
            // it neither ends the start's redelivery nor replaces its stickiness.
            boolean taskRemoved = type == 1 && res == Service.START_TASK_REMOVED_COMPLETE;
            if (r != null && type == 1 && !taskRemoved && res != Service.START_REDELIVER_INTENT) {
                // Returning from onStartCommand ends redelivery bookkeeping, but
                // the service may still be using the start's URIs asynchronously.
                // The start ID or the service lifetime retires the grant owner.
                r.deliveredStarts.remove(startId);
            }
            if (r != null && type == 1 && !taskRemoved && startId == r.lastStartId) {
                r.startResult = res;
            }
            if (r != null && type == 4) {
                // ActivityThread serializes service callbacks on its main Looper.
                // A false onUnbind reports only the service token, in dispatch order.
                IntentBindRecord b = r.pendingUnbinds.pollFirst();
                if (b != null) b.unbindPending = false;
            }
        }
        if (r == null) return;
        String what;
        switch (type) {
            case 0: what = "created"; break;          // SERVICE_DONE_EXECUTING_ANON
            case 1: what = res == Service.START_TASK_REMOVED_COMPLETE
                    ? "task removed (start id " + startId + ")"
                    : "started (start id " + startId + ", result " + res + ")"; break;
            case 2: what = "destroyed"; break;        // SERVICE_DONE_EXECUTING_STOP
            case 3: what = "rebound"; break;
            case 4: what = "unbound"; break;
            default: what = "done (" + type + ")";
        }
        SystemServer.log("serviceDoneExecuting " + r + ": " + what);
    }

    void setServiceForeground(ComponentName className, IBinder token, int id,
            Notification notification, int flags, int foregroundServiceType) {
        java.util.Map<Integer, AppOpsService.UidState> visible = mAtm.appOpsUidStates();
        mNotifications.withChannelLifecycle(() -> setServiceForegroundLocked(className, token,
                id, notification, flags, foregroundServiceType, visible));
        mPm.appOps().requestUidStateRefresh();
        Dexopt.activityChanged();
    }

    /** Android 16's default manifest permission policy, before any promotion is published. */
    private int admitForegroundType(ServiceRecord service, ApkPackage owner, int requestedType) {
        if (owner == null || owner != service.owner) {
            throw new SecurityException("Foreground service package is no longer installed");
        }
        int targetSdk = owner.parsed.getTargetSdkVersion();
        if (targetSdk >= android.os.Build.VERSION_CODES.P) {
            requireForegroundPermission(owner, android.Manifest.permission.FOREGROUND_SERVICE);
        }
        int manifestType = service.info.getForegroundServiceType();
        int type = requestedType == ServiceInfo.FOREGROUND_SERVICE_TYPE_MANIFEST
                ? manifestType : requestedType;
        if ((type & ~manifestType) != 0) {
            throw new IllegalArgumentException("Foreground service type is not declared in the manifest");
        }
        // AOSP ignores SHORT_SERVICE when another type is selected. Keep the reported
        // service type consistent, without claiming to implement its separate timeout.
        if ((type & ServiceInfo.FOREGROUND_SERVICE_TYPE_SHORT_SERVICE) != 0
                && type != ServiceInfo.FOREGROUND_SERVICE_TYPE_SHORT_SERVICE) {
            type &= ~ServiceInfo.FOREGROUND_SERVICE_TYPE_SHORT_SERVICE;
        }
        // Android waits for the call once it passes the initial permission and type
        // checks. The separate type policy can still reject the promotion.
        completeForegroundStartLocked(service);
        // These AOSP compatibility changes are queried by UID, unlike the base P
        // permission above. PlatformCompat requires the change to be enabled for
        // every installed package sharing that UID; one older sibling keeps the
        // legacy behavior. Read the current immutable package snapshot, not a cache
        // that could retain an older target after update/removal of that sibling.
        for (ApkPackage member : mPm.packages()) {
            if (member.uid() == owner.uid()
                    && member.parsed.getTargetSdkVersion() < android.os.Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                return type;
            }
        }
        if (type == ServiceInfo.FOREGROUND_SERVICE_TYPE_NONE) {
            if (requestedType == ServiceInfo.FOREGROUND_SERVICE_TYPE_MANIFEST) {
                throw new android.app.MissingForegroundServiceTypeException(
                        "Foreground service has no type declared in the manifest");
            }
            throw new android.app.InvalidForegroundServiceTypeException(
                    "Foreground service type NONE is not allowed for target SDK " + targetSdk);
        }
        for (int remaining = type; remaining != 0;) {
            int selected = Integer.highestOneBit(remaining);
            remaining &= ~selected;
            String permission = foregroundTypePermission(selected);
            if (permission != null) {
                requireForegroundPermission(owner, permission);
            } else if (selected != ServiceInfo.FOREGROUND_SERVICE_TYPE_SHORT_SERVICE
                    && (type & ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE) == 0) {
                // AOSP treats an unknown future type as NONE, unless SPECIAL_USE is
                // also declared and selected. Its ordinary permission is checked above.
                throw new android.app.InvalidForegroundServiceTypeException(
                        "Unknown foreground service type 0x" + Integer.toHexString(selected));
            }
        }
        return type;
    }

    private void requireForegroundPermission(ApkPackage owner, String permission) {
        // The service's authenticated UID owns the permission, even when a system
        // caller requests promotion. Do not authorize using the server's Binder UID.
        if (mPm.permissions().checkUidPermission(owner.uid(), permission, 0)
                != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("Foreground service in " + owner.packageName
                    + " requires " + permission);
        }
    }

    private static String foregroundTypePermission(int type) {
        // This is only the manifest ('all of') permission layer of AOSP's policy.
        // Runtime grants, AppOps, roles and device/USB prerequisites are separate.
        // FILE_MANAGEMENT is not registered in android-16.0.0_r4's default policy,
        // so it uses the unknown-type fallback. SHORT_SERVICE has no extra permission.
        return switch (type) {
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC -> android.Manifest.permission.FOREGROUND_SERVICE_DATA_SYNC;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK -> android.Manifest.permission.FOREGROUND_SERVICE_MEDIA_PLAYBACK;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_PHONE_CALL -> android.Manifest.permission.FOREGROUND_SERVICE_PHONE_CALL;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_LOCATION -> android.Manifest.permission.FOREGROUND_SERVICE_LOCATION;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE -> android.Manifest.permission.FOREGROUND_SERVICE_CONNECTED_DEVICE;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION -> android.Manifest.permission.FOREGROUND_SERVICE_MEDIA_PROJECTION;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA -> android.Manifest.permission.FOREGROUND_SERVICE_CAMERA;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE -> android.Manifest.permission.FOREGROUND_SERVICE_MICROPHONE;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_HEALTH -> android.Manifest.permission.FOREGROUND_SERVICE_HEALTH;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_REMOTE_MESSAGING -> android.Manifest.permission.FOREGROUND_SERVICE_REMOTE_MESSAGING;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_SYSTEM_EXEMPTED -> android.Manifest.permission.FOREGROUND_SERVICE_SYSTEM_EXEMPTED;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROCESSING -> android.Manifest.permission.FOREGROUND_SERVICE_MEDIA_PROCESSING;
            case ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE -> android.Manifest.permission.FOREGROUND_SERVICE_SPECIAL_USE;
            default -> null;
        };
    }

    private void setServiceForegroundLocked(ComponentName className, IBinder token, int id,
            Notification notification, int flags, int foregroundServiceType,
            java.util.Map<Integer, AppOpsService.UidState> visible) {
        ServiceRecord r;
        int previous;
        ApkPackage captured;
        ActivityTaskManagerService.ProcessRecord foregroundVisit;
        synchronized (this) {
            r = byToken(token);
            if (r == null) return;
            captured = mPm.get(r.info.packageName);
            requireServiceOwner(r);
            if (id != 0 && !serviceReviewed(r)) throw new SecurityException("Service permission review is pending");
            if (id != 0 && notification == null) throw new IllegalArgumentException("Missing foreground notification");
            previous = r.foregroundId;
            int selectedType = id == 0 ? 0 : admitForegroundType(r, captured, foregroundServiceType);
            int eligible = 0;
            AppOpsService.UidState state = captured == null ? null : visible.get(captured.uid());
            boolean whileInUse = captured != null && (captured.parsed.getTargetSdkVersion() < 30
                    || r.whileInUseAtStart || state != null && state.state() <= android.app.AppOpsManager.UID_STATE_TOP);
            // A service started while its app is background cannot manufacture while-in-use
            // camera/microphone/location access. Existing admitted capabilities survive an
            // ordinary notification update, but never gain a newly selected type in background.
            if (whileInUse) {
                if ((selectedType & ServiceInfo.FOREGROUND_SERVICE_TYPE_LOCATION) != 0) eligible |= android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_LOCATION;
                if ((selectedType & ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA) != 0) eligible |= android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_CAMERA;
                if ((selectedType & ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE) != 0) eligible |= android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_MICROPHONE;
            } else {
                if ((selectedType & ServiceInfo.FOREGROUND_SERVICE_TYPE_LOCATION) != 0) {
                    eligible |= r.foregroundCapabilities & android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_LOCATION;
                    if (captured != null && mPm.permissions().checkPermission(captured.packageName,
                            android.Manifest.permission.ACCESS_BACKGROUND_LOCATION) == android.content.pm.PackageManager.PERMISSION_GRANTED)
                        eligible |= android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_LOCATION;
                }
                if ((selectedType & ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA) != 0) eligible |= r.foregroundCapabilities & android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_CAMERA;
                if ((selectedType & ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE) != 0) eligible |= r.foregroundCapabilities & android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_MICROPHONE;
            }
            r.foregroundId = id;
            r.foregroundType = selectedType;
            r.foregroundCapabilities = eligible;
            // stopForeground ends this admission. A later foreground entry must
            // use its current eligibility, not the earlier startService visibility.
            if (id == 0 && previous != 0) r.whileInUseAtStart = false;
            r.foregroundChannelId = id == 0 ? null : notification.getChannelId();
            foregroundVisit = previous == 0 && shortcutForeground(r) ? r.app : null;
            if ((previous == 0) != (id == 0)) publishShortcutStateLocked();
        }
        if (foregroundVisit != null) {
            mAtm.noteShortcutForeground(foregroundVisit, ActivityManager.PROCESS_STATE_FOREGROUND_SERVICE);
        } else mAtm.noteShortcutForeground(null, 0);
        if (id != 0) {
            SystemServer.log("setServiceForeground " + r + ": foreground, notification " + id
                    + " (service type 0x" + Integer.toHexString(r.foregroundType) + ")");
            mNotifications.postFor(captured, r.info.packageName, null, id, notification);
        } else {
            SystemServer.log("setServiceForeground " + r + ": background"
                    + ((flags & Service.STOP_FOREGROUND_REMOVE) != 0
                            ? ", notification removed" : ""));
            if (previous != 0 && (flags & Service.STOP_FOREGROUND_REMOVE) != 0) {
                mNotifications.cancel(r.info.packageName, null, previous);
            }
        }
    }

    int getForegroundServiceType(ComponentName className, IBinder token) {
        synchronized (this) {
            ServiceRecord r = byToken(token);
            if (r != null) requireServiceOwner(r);
            return r != null && r.foregroundId != 0 ? r.foregroundType : 0;
        }
    }

    /** A shortcut exemption belongs to the admitted service and live process generation. */
    private boolean shortcutForeground(ServiceRecord service) {
        return service.foregroundId != 0 && serviceReviewed(service) && service.app != null
                && service.app.packageCode == service.owner && service.app.ready
                && !service.app.dead && !service.app.exiting && !service.app.pidSuperseded;
    }

    ShortcutProcessState.Snapshot shortcutSnapshot() { return mShortcutSnapshot; }

    /** Publish only owned service/connection metadata; no ATM lock or application callback. */
    private void publishShortcutStateLocked() {
        List<ShortcutProcessState.Owner> foreground = new ArrayList<>();
        List<ShortcutProcessState.Link> links = new ArrayList<>();
        for (ServiceRecord service : mServices.values()) {
            if (service.app == null || !serviceReviewed(service)) continue;
            ShortcutProcessState.Owner owner = new ShortcutProcessState.Owner(service.app, service.owner,
                    service.info.name, ApkPackage.ComponentKind.SERVICE);
            if (shortcutForeground(service)) foreground.add(owner);
            for (IntentBindRecord binding : service.bindings.values()) {
                for (ConnectionRecord connection : binding.connections) {
                    if (!connection.systemClient && (connection.client == null || connection.client == service.app)) continue;
                    links.add(new ShortcutProcessState.Link(connection.client, connection.clientCode, owner,
                            connection.flags, connection.systemClient, false, connection.lifetime));
                }
            }
        }
        mShortcutSnapshot = foreground.isEmpty() && links.isEmpty() ? ShortcutProcessState.Snapshot.EMPTY
                : new ShortcutProcessState.Snapshot(foreground, links);
    }

    synchronized void addAppOpsForegroundServices(java.util.Map<Integer, AppOpsService.UidState> states) {
        for (ServiceRecord service : mServices.values()) {
            if (service.foregroundId == 0 || service.app == null || service.app.dead || service.app.exiting
                    || !serviceReviewed(service)) continue;
            ApkPackage pkg = mPm.get(service.info.packageName);
            if (pkg == null || pkg != service.app.packageCode || mPm.isRemovalPending(pkg.packageName)) continue;
            AppOpsService.UidState previous = states.get(pkg.uid());
            if (previous == null) continue;
            int capabilities = previous.capabilities();
            capabilities |= service.foregroundCapabilities;
            states.put(pkg.uid(), new AppOpsService.UidState(Math.min(previous.state(),
                    android.app.AppOpsManager.UID_STATE_FOREGROUND_SERVICE), capabilities));
        }
    }

    synchronized boolean hasForegroundServiceNotification(String pkg, String channelId) {
        for (ServiceRecord record : mServices.values()) {
            if (record.foregroundId != 0 && record.info.packageName.equals(pkg)
                    && java.util.Objects.equals(record.foregroundChannelId, channelId)
                    && serviceReviewed(record)) return true;
        }
        return false;
    }

    IBinder peekService(Intent service, String resolvedType) {
        Sender sender = sender(null, null, false);
        ServiceInfo info = resolve(service, resolvedType);
        if (info == null) return null;
        enforceAccess(info, sender);
        synchronized (this) {
            ServiceRecord r = mServices.get(new ComponentName(info.packageName, info.name));
            if (r == null || !serviceReviewed(r)) return null;
            IntentBindRecord b = r.bindings.get(new Intent.FilterComparison(service));
            return b != null ? b.binder : null;
        }
    }

    // --- bringing services up and down -------------------------------------------------

    /** Guarded by this. Match AOSP's distinct publication and lifecycle states. */
    private void requestBindingLocked(ServiceRecord r, IntentBindRecord b, boolean rebind) {
        if (mServices.get(r.name) != r || r.app == null || !r.created || !serviceReviewed(r)
                || b.connections.stream().noneMatch(c -> !c.reviewPending && c.lifetime.getAsBoolean())
                || b.hasBound) return;
        if (rebind ? !b.doRebind : b.requested) return;
        if (!rebind) b.requested = true;
        b.hasBound = true;
        b.doRebind = false;
        r.bindingCalls.addLast(new BindingCall(b, r.app.thread, r.bindingGeneration,
                false, rebind, ++mBindSeq));
    }

    /** Guarded by this. Do not discard the Binder cached by the initial onBind. */
    private void requestUnbindLocked(IntentBindRecord b) {
        ServiceRecord r = b.service;
        if (!b.hasBound || r.app == null || !r.created) return;
        b.hasBound = false;
        b.doRebind = false;
        r.bindingCalls.addLast(new BindingCall(b, r.app.thread, r.bindingGeneration,
                true, false, 0));
    }

    private void drainBindingCalls(ServiceRecord r) {
        synchronized (this) {
            if (r.dispatchingBindings) return;
            r.dispatchingBindings = true;
        }
        boolean release = true;
        RuntimeException dispatchFailure = null;
        try {
            for (;;) {
                BindingCall call;
                synchronized (this) {
                    call = r.bindingCalls.pollFirst();
                    if (call == null) {
                        r.dispatchingBindings = false;
                        release = false;
                        if (dispatchFailure != null) throw dispatchFailure;
                        return;
                    }
                    if (mServices.get(r.name) != r || r.app == null || !r.created
                            || r.app.thread != call.thread || r.bindingGeneration != call.generation
                            || !serviceReviewed(r)) continue;
                    if (call.unbind) {
                        call.binding.unbindPending = true;
                        r.pendingUnbinds.addLast(call.binding);
                    }
                    call.binding.boundDispatched = !call.unbind;
                }
                long identity = Binder.clearCallingIdentity();
                try {
                    if (call.unbind) {
                        SystemServer.log("scheduleUnbindService " + r);
                        call.thread.scheduleUnbindService(r, call.binding, call.binding.intent);
                    } else {
                        SystemServer.log("scheduleBindService " + r + (call.rebind ? " (rebind)" : ""));
                        call.thread.scheduleBindService(r, call.binding, call.binding.intent, call.rebind,
                                ActivityManager.PROCESS_STATE_SERVICE, call.sequence);
                    }
                } catch (RemoteException e) {
                    SystemServer.log("service binding callback " + r + ": " + e);
                } catch (RuntimeException e) {
                    // A local application-thread implementation can throw after
                    // synchronous reentry queued another call. Drain that work
                    // before returning the original failure to the caller.
                    if (dispatchFailure == null) dispatchFailure = e;
                } finally {
                    Binder.restoreCallingIdentity(identity);
                }
            }
        } finally {
            if (release) synchronized (this) { r.dispatchingBindings = false; }
            // A final unbind/stop can arrive while another thread owns this
            // queue. Teardown must follow all admitted binding submissions.
            cancelUnreviewedWork(r);
            maybeBringDown(r);
        }
    }

    /** Guarded by this. An old process's cache/acknowledgements cannot revive a binding. */
    private void resetBindingsLocked(ServiceRecord r) {
        r.bindingGeneration++;
        r.bindingCalls.clear();
        r.pendingUnbinds.clear();
        for (IntentBindRecord b : r.bindings.values()) {
            b.requested = b.received = b.hasBound = b.boundDispatched = b.doRebind = b.unbindPending = false;
            b.binder = null;
        }
    }

    private boolean serviceCurrent(ServiceRecord r) {
        return !r.disabled && r.owner != null && mPm.get(r.info.packageName) == r.owner
                && !mPm.isRemovalPending(r.info.packageName) && r.owner.componentEnabled(r.info.name, ApkPackage.ComponentKind.SERVICE);
    }

    private boolean serviceReviewed(ServiceRecord r) {
        return serviceCurrent(r) && !mPm.permissions().isReviewRequired(r.owner);
    }

    /** Guarded by this. Retire queued authority without entering any application. */
    private void pruneRetired(ServiceRecord r) {
        r.pendingStarts.removeIf(start -> !start.lifetime.getAsBoolean());
        if (!r.startLifetime.getAsBoolean()) {
            r.startRequested = false;
            r.lastStartIntent = null;
            completeForegroundStartLocked(r);
        }
        boolean changed = false;
        for (IntentBindRecord binding : r.bindings.values()) {
            changed |= binding.connections.removeIf(connection -> {
                if (connection.lifetime.getAsBoolean()) return false;
                List<ConnectionRecord> owned = mConnections.get(connection.conn.asBinder());
                if (owned != null) {
                    owned.remove(connection);
                    if (owned.isEmpty()) mConnections.remove(connection.conn.asBinder());
                }
                return true;
            });
        }
        if (changed) publishShortcutStateLocked();
    }

    private synchronized boolean workCurrent(ServiceRecord r) {
        pruneRetired(r);
        if (mServices.get(r.name) != r || !serviceReviewed(r)) return false;
        if (r.startRequested) return true;
        for (IntentBindRecord binding : r.bindings.values()) {
            if (binding.connections.stream().anyMatch(c -> !c.reviewPending)) return true;
        }
        return false;
    }

    /** ActiveServices.bringUpServiceLocked: create, then the starts and bind requests. */
    private void bringUp(ServiceRecord r) {
        if (!workCurrent(r)) { cancelUnreviewedWork(r); maybeBringDown(r); return; }
        mAtm.withProcess(r.owner, r.info.name, ApkPackage.ComponentKind.SERVICE,
                r.info.processName, "service " + r, app -> {
            synchronized (this) {
                if (!workCurrent(r) || r.bringingUp || r.app != null && r.app != app) return;
                r.app = app;
                r.bringingUp = true;
                publishShortcutStateLocked();
            }
            mAtm.noteShortcutForeground(null, 0);
            boolean release = true;
            try {
                for (;;) {
                    boolean create;
                    List<PendingStart> starts;
                    List<IntentBindRecord> binds = new ArrayList<>();
                    synchronized (this) {
                        if (!workCurrent(r)) break;
                        create = !r.created;
                        r.created = true;
                        if (create) r.createdAt = SystemClock.uptimeMillis();
                        starts = new ArrayList<>(r.pendingStarts);
                        r.pendingStarts.clear();
                        for (IntentBindRecord b : r.bindings.values()) {
                            if (!b.requested && !b.hasBound && !b.connections.isEmpty()) binds.add(b);
                        }
                        if (!create && starts.isEmpty() && binds.isEmpty()) {
                            r.bringingUp = false;
                            release = false;
                            break;
                        }
                    }
                    if (create) {
                        if (!workCurrent(r)) {
                            synchronized (this) { r.created = false; }
                            break;
                        }
                        SystemServer.log("scheduleCreateService " + r + " in " + app);
                        app.thread.scheduleCreateService(r, r.info,
                                CompatibilityInfo.DEFAULT_COMPATIBILITY_INFO,
                                ActivityManager.PROCESS_STATE_SERVICE);
                    }
                    // Creation may synchronously disable this component or retire a
                    // sender. The accepted start must still be live at submission.
                    List<ServiceStartArgs> currentStarts = new ArrayList<>();
                    for (PendingStart start : starts) {
                        synchronized (this) {
                            if (!start.lifetime.getAsBoolean() || !serviceReviewed(r) || !r.startRequested) continue;
                            if (start.args.taskRemoved) {
                                // onTaskRemoved: no grants, no redelivery after a crash.
                                currentStarts.add(start.args);
                                continue;
                            }
                            if (!start.grants.isEmpty()) {
                                IBinder owner = new Binder();
                                mAtm.uriGrants().publish(owner, start.grants);
                                r.startGrantOwners.put(start.args.startId, owner);
                            }
                            r.deliveredStarts.put(start.args.startId, start);
                            currentStarts.add(start.args);
                        }
                    }
                    if (!currentStarts.isEmpty()) {
                        boolean dispatch;
                        synchronized (this) {
                            dispatch = r.app == app && workCurrent(r);
                            if (dispatch) scheduleForegroundStartDeadlineLocked(r, app);
                        }
                        if (dispatch) {
                            SystemServer.log("scheduleServiceArgs " + r + ": " + currentStarts.size()
                                    + " start(s)");
                            app.thread.scheduleServiceArgs(r, new ParceledListSlice<>(currentStarts));
                        }
                    }
                    for (IntentBindRecord b : binds) {
                        synchronized (this) {
                            pruneRetired(r);
                            requestBindingLocked(r, b, false);
                        }
                        drainBindingCalls(r);
                    }
                }
            } catch (RemoteException e) {
                SystemServer.log("bringing up " + r + " failed: " + e);
            } finally {
                if (release) synchronized (this) { r.bringingUp = false; }
                // A disabled record can already have been replaced by a fresh one.
                // Finish this record only after its admitted submissions return.
                cancelUnreviewedWork(r);
                maybeBringDown(r);
            }
        }, () -> {
            // An attachment can reject a disabled target before PM's event runs.
            if (workCurrent(r)) scheduleRestart(r);
            else { cancelUnreviewedWork(r); maybeBringDown(r); }
        });
    }

    /** Revalidation may retire queued work; settle it while retaining explicit review waiters. */
    private void cancelUnreviewedWork(ServiceRecord r) {
        List<ConnectionRecord> canceled = new ArrayList<>();
        synchronized (this) {
            if (r.owner == null || !mPm.permissions().isReviewRequired(r.owner)) return;
            completeForegroundStartLocked(r);
            r.startRequested = false;
            r.lastStartIntent = null;
            r.pendingStarts.clear();
            clearStartGrants(r, Integer.MAX_VALUE);
            resetBindingsLocked(r);
            for (IntentBindRecord b : r.bindings.values()) {
                b.connections.removeIf(c -> {
                    if (c.reviewPending) return false;
                    canceled.add(c);
                    List<ConnectionRecord> owned = mConnections.get(c.conn.asBinder());
                    if (owned != null) {
                        owned.remove(c);
                        if (owned.isEmpty()) mConnections.remove(c.conn.asBinder());
                    }
                    return true;
                });
            }
            publishShortcutStateLocked();
        }
        mAtm.noteShortcutForeground(null, 0);
        for (ConnectionRecord c : canceled) connected(c, null, true);
        maybeBringDown(r);
    }

    /** Arm just before giving the attached process its start arguments. Guarded by this. */
    private void scheduleForegroundStartDeadlineLocked(ServiceRecord r,
            ActivityTaskManagerService.ProcessRecord app) {
        if (!r.foregroundStartRequired || r.foregroundStartDeadline != null) return;
        ForegroundStartDeadline deadline = new ForegroundStartDeadline(app);
        r.foregroundStartDeadline = deadline;
        deadline.future = mForegroundStarts.schedule(() -> foregroundStartTimedOut(r, deadline),
                FOREGROUND_START_TIMEOUT_MS, TimeUnit.MILLISECONDS);
    }

    private void cancelForegroundStartDeadlineLocked(ServiceRecord r) {
        ForegroundStartDeadline deadline = r.foregroundStartDeadline;
        r.foregroundStartDeadline = null;
        if (deadline != null) deadline.future.cancel(false);
    }

    private void completeForegroundStartLocked(ServiceRecord r) {
        r.foregroundStartRequired = false;
        cancelForegroundStartDeadlineLocked(r);
    }

    private void foregroundStartTimedOut(ServiceRecord r, ForegroundStartDeadline deadline) {
        boolean reportFailure;
        synchronized (this) {
            if (r.foregroundStartDeadline != deadline || r.app != deadline.app
                    || mServices.get(r.name) != r || !serviceCurrent(r)
                    || deadline.app.dead || deadline.app.exiting) return;
            cancelForegroundStartDeadlineLocked(r);
            r.foregroundStartRequired = false;
            r.startRequested = false;
            r.lastStartIntent = null;
            r.pendingStarts.clear();
            clearStartGrants(r, Integer.MAX_VALUE);
            // An auto-create binding can keep the instance alive. Teardown will
            // report the failure when its last owner releases it.
            reportFailure = !r.hasAutoCreateConnections();
            if (!reportFailure) r.foregroundStartFailureOwed = true;
        }
        if (reportFailure) reportForegroundStartFailure(r, deadline.app);
        maybeBringDown(r);
    }

    /** Report to the original app thread, never to a process selected by recycled PID. */
    private void reportForegroundStartFailure(ServiceRecord r, ActivityTaskManagerService.ProcessRecord app) {
        if (app == null || app.dead || app.exiting || !serviceCurrent(r)) return;
        String message = "Context.startForegroundService() did not then call Service.startForeground(): " + r;
        SystemServer.log(message);
        if (app.pid == android.os.Process.myPid()) return;
        long identity = Binder.clearCallingIdentity();
        try {
            app.thread.scheduleCrash(message, ForegroundServiceDidNotStartInTimeException.TYPE_ID,
                    ForegroundServiceDidNotStartInTimeException.createExtrasForService(r.name));
        } catch (RemoteException | RuntimeException e) {
            SystemServer.log("Unable to report foreground service start failure for " + r + ": " + e);
        } finally {
            Binder.restoreCallingIdentity(identity);
        }
    }

    private void clearStartGrants(ServiceRecord r, int throughId) {
        r.deliveredStarts.keySet().removeIf(id -> id <= throughId);
        UriGrants grants = mAtm.uriGrants();
        r.startGrantOwners.entrySet().removeIf(entry -> {
            if (entry.getKey() > throughId) return false;
            if (grants != null) grants.revokeByOwner(entry.getValue());
            return true;
        });
    }

    /** ActiveServices.bringDownServiceIfNeededLocked: destroy it if nothing keeps it. */
    private void maybeBringDown(ServiceRecord r) {
        if (!r.disabled && !serviceCurrent(r)) {
            stopServices(candidate -> candidate == r && !serviceCurrent(candidate), true);
            return;
        }
        ActivityTaskManagerService.ProcessRecord missingPromotion;
        synchronized (this) {
            pruneRetired(r);
            if (r.startRequested || r.hasAutoCreateConnections() || r.hasPendingReviews()) return;
            if (r.stopped || mServices.get(r.name) != r && !r.disabled) return;
            if (r.dispatchingBindings || r.bringingUp) return;
            r.stopped = true;
            missingPromotion = r.foregroundStartRequired || r.foregroundStartFailureOwed ? r.app : null;
            r.foregroundStartFailureOwed = false;
            completeForegroundStartLocked(r);
            mServices.remove(r.name, r);
            resetBindingsLocked(r);
            if (r.restart != null) { r.restart.cancel(false); r.restart = null; }
            for (IntentBindRecord b : r.bindings.values()) {
                for (ConnectionRecord c : b.connections) {
                    List<ConnectionRecord> l = mConnections.get(c.conn.asBinder());
                    if (l != null) l.remove(c);
                }
            }
            publishShortcutStateLocked();
        }
        // Stopping before calling startForeground does not fulfill the start contract.
        reportForegroundStartFailure(r, missingPromotion);
        // Removing the service also removes its foreground capabilities even if
        // another service or an activity keeps the process alive.
        mAtm.noteShortcutForeground(null, 0);
        mPm.appOps().requestUidStateRefresh();
        Dexopt.activityChanged();
        synchronized (this) { clearStartGrants(r, Integer.MAX_VALUE); }
        if (r.foregroundId != 0) mNotifications.cancel(r.info.packageName, null, r.foregroundId);
        if (r.app == null || !r.created || mPm.permissions().isReviewRequired(r.owner)) return;
        for (IntentBindRecord binding : r.teardownBindings) {
            try { r.app.thread.scheduleUnbindService(r, binding, binding.intent); }
            catch (RemoteException | RuntimeException e) { SystemServer.log("teardown unbind " + r + ": " + e); }
        }
        r.teardownBindings.clear();
        SystemServer.log("scheduleStopService " + r);
        try {
            r.app.thread.scheduleStopService(r);
        } catch (RemoteException | RuntimeException e) {
            SystemServer.log("scheduleStopService " + r + ": " + e);
        }
        // A process kept by the service alone ends now (scheduleExit follows the stop).
        if (!r.preserveProcessOnStop) mAtm.maybeExit(r.app);
    }

    /** Whether a service runs (or is being brought up) in the process. */
    synchronized boolean hasServices(ActivityTaskManagerService.ProcessRecord app) {
        for (ServiceRecord r : mServices.values()) {
            if (r.app == app) return true;
        }
        return false;
    }

    /** Whether a service in the process is in the foreground (startForeground). */
    synchronized boolean hasForegroundService(ActivityTaskManagerService.ProcessRecord app) {
        for (ServiceRecord r : mServices.values()) {
            if (r.app == app && r.foregroundId != 0) return true;
        }
        return false;
    }

    /**
     * Whether a service of the process is in use, as OomAdjuster ranks a service process
     * above a cached one: a service still being brought up or with a restart pending, a
     * started (or foreground) service, or one bound by another process or by the system
     * (JobScheduler, sync). A binding from the process itself does not count ("binding to
     * oneself is not interesting"): such a process is cached and may be reaped.
     */
    synchronized boolean inUse(ActivityTaskManagerService.ProcessRecord app) {
        IBinder self = app.thread != null ? app.thread.asBinder() : null;
        for (ServiceRecord r : mServices.values()) {
            if (r.app != app) continue;
            if (!r.created || r.restart != null || r.startRequested || !r.pendingStarts.isEmpty()
                    || r.foregroundId != 0) return true;
            for (IntentBindRecord b : r.bindings.values()) {
                for (ConnectionRecord c : b.connections) {
                    if (c.caller == null || !c.caller.equals(self)) return true;
                }
            }
        }
        return false;
    }

    /**
     * Discard a committed cached exit's unused/self-bound services before admitting a
     * new client. The service monitor also guards the reaper's final inUse check, so a
     * real new binding either prevented the exit or gets a fresh service record.
     */
    synchronized void retireCachedServices(ActivityTaskManagerService.ProcessRecord app) {
        if (!app.exiting || !app.reaped || inUse(app)) {
            throw new IllegalStateException("Cannot retire services of a process still in use");
        }
        mServices.values().removeIf(r -> {
            if (r.app != app) return false;
            completeForegroundStartLocked(r);
            resetBindingsLocked(r);
            clearStartGrants(r, Integer.MAX_VALUE);
            return true;
        });
        mConnections.entrySet().removeIf(e -> {
            e.getValue().removeIf(c -> c.binding.service.app == app);
            return e.getValue().isEmpty();
        });
        publishShortcutStateLocked();
    }

    /** Explicit force-stop/uninstall also cancels a service waiting for its retry timer. */
    void stopPackage(String packageName) {
        stopServices(record -> packageName.equals(record.info.packageName), false);
    }

    void cleanupDisabledPackageComponents(PackageManagerService.EnabledChange change) {
        stopServices(record -> change.disables(mPm, record.owner, record.info.name, ApkPackage.ComponentKind.SERVICE), true);
    }

    /** Guarded by this. App clients still own an unbind after onBindingDied. */
    private void retireConnectionsLocked(ServiceRecord r, List<ConnectionRecord> terminated) {
        for (IntentBindRecord binding : r.bindings.values()) {
            for (ConnectionRecord connection : binding.connections) {
                terminated.add(connection);
                // Server-local consumers use raw IServiceConnection and release
                // their resources in their own terminal callback.
                if (connection.systemClient) {
                    IBinder token = connection.conn.asBinder();
                    List<ConnectionRecord> owned = mConnections.get(token);
                    if (owned != null) {
                        owned.remove(connection);
                        if (owned.isEmpty()) mConnections.remove(token);
                    }
                }
            }
            binding.connections.clear();
        }
    }

    private void stopServices(Predicate<ServiceRecord> selected, boolean disabled) {
        List<ServiceRecord> stopped = new ArrayList<>();
        List<ConnectionRecord> terminated = new ArrayList<>();
        synchronized (this) {
            for (ServiceRecord r : mServices.values()) {
                if (!selected.test(r)) continue;
                r.disabled |= disabled;
                r.preserveProcessOnStop |= disabled;
                r.startRequested = false;
                r.lastStartIntent = null;
                completeForegroundStartLocked(r);
                r.pendingStarts.clear();
                clearStartGrants(r, Integer.MAX_VALUE);
                // A running binding dispatch may defer the final stop, but a
                // stop must not allow its queued callbacks to run first.
                for (IntentBindRecord binding : r.bindings.values()) {
                    if (binding.boundDispatched) r.teardownBindings.add(binding);
                }
                resetBindingsLocked(r);
                if (r.restart != null) { r.restart.cancel(false); r.restart = null; }
                retireConnectionsLocked(r, terminated);
                stopped.add(r);
            }
            publishShortcutStateLocked();
        }
        mAtm.noteShortcutForeground(null, 0);
        for (ConnectionRecord c : terminated) connected(c, null, true);
        for (ServiceRecord r : stopped) maybeBringDown(r);
    }

    /** The process went away: release dead bindings and recover Android sticky services. */
    void processDied(ActivityTaskManagerService.ProcessRecord app) {
        List<ServiceRecord> recovered = new ArrayList<>();
        List<ServiceRecord> reconsider = new ArrayList<>();
        List<ConnectionRecord> internalDisconnects = new ArrayList<>();
        List<ConnectionRecord> terminated = new ArrayList<>();
        synchronized (this) {
            // A dead client's BIND_AUTO_CREATE must not keep somebody else's process
            // alive forever. System-owned bindings have no app caller and survive.
            mConnections.entrySet().removeIf(entry -> {
                entry.getValue().removeIf(c -> {
                    if (c.caller == null || !c.caller.equals(app.thread.asBinder())) return false;
                    c.binding.connections.remove(c);
                    if (c.binding.connections.isEmpty() && c.binding.service.app != app) {
                        requestUnbindLocked(c.binding);
                    }
                    if (!reconsider.contains(c.binding.service)) reconsider.add(c.binding.service);
                    return true;
                });
                return entry.getValue().isEmpty();
            });
            for (ServiceRecord r : new ArrayList<>(mServices.values())) {
                if (r.app != app) continue;
                pruneRetired(r);
                List<PendingStart> redeliver = new ArrayList<>(r.deliveredStarts.values());
                clearStartGrants(r, Integer.MAX_VALUE);
                if (!app.exiting || app.reaped || app.recoverAfterPidSupersession) {
                    List<PendingStart> pending = new ArrayList<>(r.pendingStarts);
                    r.pendingStarts.clear();
                    for (PendingStart old : redeliver) {
                        if (!old.lifetime.getAsBoolean()) continue;
                        PendingStart again = new PendingStart(new ServiceStartArgs(old.args.taskRemoved,
                                old.args.startId, Service.START_FLAG_REDELIVERY, old.args.args), old.lifetime);
                        again.grants = old.grants;
                        r.pendingStarts.add(again);
                    }
                    r.pendingStarts.addAll(pending);
                }
                if (r.foregroundId != 0) {
                    mNotifications.cancel(r.info.packageName, null, r.foregroundId);
                    r.foregroundId = 0;
                    r.foregroundType = 0;
                    mPm.appOps().requestUidStateRefresh();
                    Dexopt.activityChanged();
                    r.foregroundChannelId = null;
                }
                cancelForegroundStartDeadlineLocked(r);
                r.foregroundStartFailureOwed = false;
                r.app = null;
                r.created = false;
                resetBindingsLocked(r);
                boolean started = r.startRequested && (r.startResult != Service.START_NOT_STICKY
                        || !r.pendingStarts.isEmpty());
                if (!started) {
                    r.startRequested = false;
                    completeForegroundStartLocked(r);
                }
                // Intentional force-stop suppresses recovery. Cached retirement removes
                // unused/self-bound records at commit; if active work still survives here,
                // its process may be restarted just as after an ordinary process death.
                // Superseding a running PID also blocks new work without turning its
                // eventual death into an intentional stop of its existing services.
                boolean recover = (!app.exiting || app.reaped || app.recoverAfterPidSupersession)
                        && (started || r.hasAutoCreateConnections())
                        && r.owner != null && r.owner.serviceInfo(r.info.name, 0) != null;
                if (serviceReviewed(r) && recover) {
                    if (r.startRequested && r.pendingStarts.isEmpty() && started) {
                        Intent redelivery = r.startResult == Service.START_REDELIVER_INTENT
                                && r.lastStartIntent != null ? new Intent(r.lastStartIntent) : null;
                        int flags = redelivery != null ? Service.START_FLAG_REDELIVERY : 0;
                        r.pendingStarts.add(new PendingStart(new ServiceStartArgs(false,
                                ++r.lastStartId, flags, redelivery), r.startLifetime));
                    }
                    if (SystemClock.uptimeMillis() - r.createdAt > 60_000) r.restartAttempts = 0;
                    recovered.add(r);
                } else {
                    r.startRequested = false;
                    completeForegroundStartLocked(r);
                    mServices.remove(r.name);
                    retireConnectionsLocked(r, terminated);
                }
            }
            // LoadedApk monitors each published remote Binder. Synthesizing a
            // null publication on a recoverable crash would signal onNullBinding.
            // Preserve the direct disconnect for existing server-local callbacks.
            for (ServiceRecord r : recovered) {
                for (IntentBindRecord b : r.bindings.values()) {
                    for (ConnectionRecord c : b.connections) {
                        if (c.systemClient) internalDisconnects.add(c);
                    }
                }
            }
            publishShortcutStateLocked();
        }
        for (ConnectionRecord c : terminated) connected(c, null, true);
        for (ConnectionRecord c : internalDisconnects) connected(c, null);
        for (ServiceRecord r : reconsider) {
            drainBindingCalls(r);
            maybeBringDown(r);
        }
        for (ServiceRecord r : recovered) scheduleRestart(r);
    }

    private void scheduleRestart(ServiceRecord r) {
        synchronized (this) {
            if (mServices.get(r.name) != r || r.restart != null) return;
            long delay = Math.min(60_000, 1000L << Math.min(r.restartAttempts++, 6));
            SystemServer.log("restarting service " + r + " after " + delay + " ms");
            r.restart = mRestarts.schedule(() -> {
                cancelUnreviewedWork(r);
                synchronized (ActiveServices.this) {
                    r.restart = null;
                    pruneRetired(r);
                    if (mServices.get(r.name) != r
                            || !serviceReviewed(r) || r.owner.serviceInfo(r.info.name, 0) == null
                            || (!r.startRequested && !r.hasAutoCreateConnections())) return;
                }
                try { bringUp(r); }
                catch (RuntimeException e) {
                    SystemServer.log("restarting service " + r + " failed: " + e);
                    scheduleRestart(r);
                }
            }, delay, TimeUnit.MILLISECONDS);
        }
    }
}
