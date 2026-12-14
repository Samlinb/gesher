/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.app.ActivityManager;
import android.app.IApplicationThread;
import android.content.IIntentReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.content.res.CompatibilityInfo;
import android.os.Bundle;
import android.os.Binder;
import android.os.IBinder;
import android.os.Process;
import android.os.RemoteException;
import android.os.Parcel;
import android.os.SystemClock;

import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.Collections;
import java.util.IdentityHashMap;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.ScheduledThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;

/**
 * Broadcasts, lite (BroadcastController and BroadcastQueue): receivers registered at run
 * time ({@code registerReceiver}) and the manifest's {@code <receiver>}s. Ordered sends
 * retain results through explicit receiver completion and one final caller callback.
 * Mutable sticky broadcasts are unsupported.
 *
 * <ul>
 * <li>A registered receiver gets an implicit broadcast its filter matches, through its
 *     process's {@code scheduleRegisteredReceiver} (→ the LoadedApk ReceiverDispatcher →
 *     onReceive on the main thread).
 * <li>A manifest receiver gets a broadcast naming it (explicit), or an implicit one sent
 *     to its package ({@code setPackage}) that its filter matches, as Android delivers
 *     implicit broadcasts to manifest receivers only then: {@code scheduleReceiver} (→
 *     handleReceiver: a new instance, onReceive, {@code finishReceiver}).
 * </ul>
 */
final class BroadcastController {
    private final ActivityTaskManagerService mAtm;
    private final PackageManagerService mPm;
    private final CallerIdentity mCallers;
    private Runnable mBeforeSenderAuthentication; // Server-local direct-caller race fixture.
    private static final long RECEIVER_TIMEOUT_MS = 180_000;
    // Android never refuses an acknowledged send for the length of its queue (AOSP's
    // BroadcastProcessQueue only stops deferring a receiving process once
    // bcast_max_pending_broadcasts, 256, are pending for it). Apps rely on that: one that
    // sends an ordered broadcast on each activity lifecycle event, to a process of its own
    // that is still starting, has several pending in its first second (#808). Gesher still
    // bounds what pending sends retain, at limits no ordinary app reaches: counts on the
    // same scale as AOSP's, and byte budgets charged with each send's worst case (see
    // orderedCharge).
    private static final int MAX_ORDERED = 1024, MAX_ORDERED_PER_SENDER = 256, MAX_ORDERED_TARGETS = 128;
    private static final long MAX_ORDERED_BYTES = 48L << 20, MAX_ORDERED_BYTES_PER_SENDER = 16L << 20;
    /** The largest results a receiver may set: resultExtras' and resultData's limits. */
    private static final long MAX_RESULT_BYTES = 256 * 1024 + 2 * 65536;
    /**
     * What a pending send retains per receiver it targets: its record and, for a manifest
     * receiver, the ActivityInfo copy with the ApplicationInfo and meta-data it holds.
     */
    private static final long ORDERED_TARGET_BYTES = 8 * 1024;
    private static final long MAX_ORDERED_MILLIS = 5 * 60_000;
    private final long mReceiverTimeoutMillis;
    private final ScheduledThreadPoolExecutor mTimeouts = new ScheduledThreadPoolExecutor(1, r -> {
        Thread thread = new Thread(r, "broadcast-timeout");
        thread.setDaemon(true);
        return thread;
    });

    private static final class Sender {
        final String packageName;
        final int uid;
        final boolean system;
        final BooleanSupplier lifetime;
        final BooleanSupplier acceptance;
        Sender(String packageName, int uid, boolean system, BooleanSupplier lifetime) {
            this(packageName, uid, system, lifetime, lifetime);
        }
        Sender(String packageName, int uid, boolean system, BooleanSupplier lifetime, BooleanSupplier acceptance) {
            this.packageName = packageName; this.uid = uid; this.system = system;
            this.lifetime = lifetime;
            this.acceptance = acceptance;
        }
    }

    private static final class ReceiverFilter {
        final IntentFilter filter;
        final String permission;
        final boolean exported;
        ReceiverFilter(IntentFilter filter, String permission, int flags) {
            this.filter = new IntentFilter(filter);
            this.permission = permission;
            exported = (flags & Context.RECEIVER_EXPORTED) != 0;
        }
    }

    /** A registered receiver: ReceiverList, with its filters. */
    private static final class ReceiverList {
        final IIntentReceiver receiver;
        final ActivityTaskManagerService.ProcessRecord app;
        final String packageName;
        final ApkPackage owner;
        final List<ReceiverFilter> filters = new ArrayList<>();

        ReceiverList(IIntentReceiver receiver, ActivityTaskManagerService.ProcessRecord app,
                String packageName, ApkPackage owner) {
            this.receiver = receiver;
            this.app = app;
            this.packageName = packageName;
            this.owner = owner;
        }
    }

    // Guarded by this.
    private final Map<IBinder, ReceiverList> mRegistered = new LinkedHashMap<>();
    private final List<ManifestDelivery> mManifest = new ArrayList<>();
    private final List<OrderedBroadcast> mOrdered = new ArrayList<>();
    private final Map<ActivityTaskManagerService.ProcessRecord, OrderedDelivery> mOrderedActive =
            new IdentityHashMap<>();
    private long mNextReservation;
    private boolean mOrderedPumping;
    private final Set<ActivityTaskManagerService.ProcessRecord> mTimedOut =
            Collections.newSetFromMap(new IdentityHashMap<>());

    /** Reservations exist before any callback, including while a process is starting. */
    private static final class ManifestDelivery {
        final ActivityInfo info;
        final Intent intent;
        final ApkPackage owner;
        final int sendingUid;
        final String sendingPackage;
        final Sender sender;
        ActivityTaskManagerService.ProcessRecord app;
        boolean dispatched;
        ScheduledFuture<?> timeout;
        long timeoutGeneration;
        long sequence;

        ManifestDelivery(ActivityInfo info, Intent intent, ApkPackage owner, Sender sender) {
            this.info = info;
            this.intent = new Intent(intent).setComponent(
                    new android.content.ComponentName(info.packageName, info.name));
            this.owner = owner;
            sendingUid = sender.uid;
            sendingPackage = sender.packageName;
            this.sender = sender;
        }
    }

    private static final class OrderedTarget {
        final ReceiverList registered;
        final ReceiverFilter filter;
        final ActivityInfo info;
        final ApkPackage owner;
        final int priority;
        OrderedTarget(ReceiverList registered, ReceiverFilter filter) {
            this.registered = registered; this.filter = filter; info = null;
            owner = registered.owner; priority = filter.filter.getPriority();
        }
        OrderedTarget(ActivityInfo info, ApkPackage owner, int priority) {
            registered = null; filter = null; this.info = new ActivityInfo(info);
            this.owner = owner; this.priority = priority;
        }
        String packageName() { return registered != null ? registered.packageName : info.packageName; }
    }

    private static final class OrderedBroadcast {
        final Intent intent;
        final String resolvedType;
        final Sender sender;
        final ApkPackage senderCode;
        final ActivityTaskManagerService.ProcessRecord senderApp;
        final List<OrderedTarget> targets;
        final String[] required, excluded, excludedPackages;
        final boolean ordered;
        /** What this send may retain while pending (orderedCharge), against the queue budgets. */
        final long bytes;
        IIntentReceiver resultTo;
        int next, resultCode;
        String resultData;
        Bundle resultExtras;
        boolean aborted, expired, finalizing;
        OrderedDelivery active;
        ScheduledFuture<?> deadline;
        OrderedBroadcast(Intent intent, String resolvedType, Sender sender, ApkPackage senderCode,
                ActivityTaskManagerService.ProcessRecord senderApp, List<OrderedTarget> targets,
                String[] required, String[] excluded, String[] excludedPackages, boolean ordered,
                IIntentReceiver resultTo, int code, String data, Bundle extras, long bytes) {
            this.intent = intent; this.resolvedType = resolvedType; this.sender = sender;
            this.senderCode = senderCode; this.senderApp = senderApp; this.targets = targets;
            this.required = required; this.excluded = excluded; this.excludedPackages = excludedPackages;
            this.ordered = ordered; this.resultTo = resultTo; this.bytes = bytes;
            resultCode = code; resultData = data; resultExtras = extras;
        }
    }

    private static final class OrderedDelivery {
        final OrderedBroadcast chain;
        final OrderedTarget target;
        final long sequence;
        ActivityTaskManagerService.ProcessRecord app;
        boolean starting, dispatched, finished;
        ScheduledFuture<?> timeout;
        long timeoutGeneration;
        OrderedDelivery(OrderedBroadcast chain, OrderedTarget target, long sequence) {
            this.chain = chain; this.target = target; this.sequence = sequence;
            app = target.registered != null ? target.registered.app : null;
        }
    }

    /** Full public send path; private system dispatch continues to use the legacy overloads. */
    int broadcastIntent(IApplicationThread caller, Intent intent, String resolvedType,
            String callingPackage, int callingPid, IIntentReceiver resultTo, int resultCode,
            String resultData, Bundle resultExtras, String[] requiredPermissions,
            String[] excludePermissions, String[] excludePackages, boolean ordered) {
        Sender origin = sender(callingPackage, callingPid);
        ActivityTaskManagerService.ProcessRecord app = mAtm.callerProcess(callingPid);
        // The standalone driver has no attached server process. Its local,
        // unacknowledged sends still pass through the ordinary sender policy.
        if (!ordered && resultTo == null && app == null
                && callingPid == Process.myPid() && callingPid == Binder.getCallingPid()) {
            return broadcastIntent(intent, resolvedType, origin,
                    requiredPermissions, excludePermissions, excludePackages);
        }
        if (caller != null && (app == null || app.exiting || app.thread == null
                || !caller.asBinder().equals(app.thread.asBinder())
                || callingPid != Binder.getCallingPid() || app.uid != Binder.getCallingUid())) {
            throw new SecurityException("Broadcast sender requires its own attached application thread");
        }
        if (caller == null && !mCallers.isSystem()) {
            throw new SecurityException("Missing broadcast application thread");
        }
        if (!ordered && resultTo == null) {
            return broadcastIntent(intent, resolvedType, origin,
                    requiredPermissions, excludePermissions, excludePackages);
        }
        return broadcastAcknowledged(intent, resolvedType, origin, app, resultTo, resultCode,
                resultData, resultExtras, requiredPermissions, excludePermissions, excludePackages, ordered);
    }

    /** The creator was verified before clearing transport identity in PendingIntents. */
    int broadcastIntentForPendingIntent(Intent intent, String resolvedType, String packageName,
            String requiredPermission, BooleanSupplier lifetime, int code, IIntentReceiver finishedReceiver) {
        if (!lifetime.getAsBoolean()) return ActivityManager.START_CANCELED;
        Sender origin = sender(packageName, Process.myPid(), lifetime);
        return broadcastAcknowledged(intent, resolvedType, origin, null, finishedReceiver, code,
                null, null, requiredPermission == null ? null : new String[]{requiredPermission},
                null, null, true);
    }

    private int broadcastAcknowledged(Intent intent, String resolvedType, Sender origin,
            ActivityTaskManagerService.ProcessRecord app, IIntentReceiver resultTo, int resultCode,
            String resultData, Bundle resultExtras, String[] requiredPermissions,
            String[] excludePermissions, String[] excludePackages, boolean ordered) {
        if (intent == null) throw new IllegalArgumentException("Missing broadcast intent");
        Intent snapshot = new Intent(intent);
        validateBroadcastSender(origin, snapshot);
        int intentBytes = boundedIntent(snapshot);
        deliverToSystemReceivers(snapshot);
        String[] required = copy(requiredPermissions), excluded = copy(excludePermissions),
                excludedPackages = copy(excludePackages);
        boolean reviewDeferred = deferExplicitReceiverReview(snapshot, resolvedType, origin,
                required, excluded, excludedPackages);
        Bundle extras = resultExtras(resultExtras);
        if (resultData != null && resultData.length() > 65536) throw new IllegalArgumentException("Broadcast result data too large");
        long resultBytes = parcelSize(extras) + (resultData == null ? 0 : 2L * resultData.length());
        long filterBytes = stringBytes(resolvedType) + stringBytes(required) + stringBytes(excluded)
                + stringBytes(excludedPackages);
        List<OrderedTarget> targets = new ArrayList<>();
        synchronized (this) {
            if (snapshot.getComponent() == null) for (ReceiverList rl : mRegistered.values()) {
                if (snapshot.getPackage() != null && !snapshot.getPackage().equals(rl.packageName)
                        || !receiverPermissions(rl.packageName, required, excluded, excludedPackages)) continue;
                ReceiverFilter best = null;
                String type = resolvedType != null ? resolvedType : snapshot.getType();
                for (ReceiverFilter filter : rl.filters) {
                    if (registeredAllowed(origin, rl, filter)
                            && ResolverCandidates.isCandidate(filter.filter, snapshot.getAction(),
                                    type, snapshot.getScheme())
                            && filter.filter.match(snapshot.getAction(), type, snapshot.getScheme(),
                                    snapshot.getData(), snapshot.getCategories(), "gesher") >= 0
                            && (best == null || filter.filter.getPriority() > best.filter.getPriority())) best = filter;
                }
                if (best != null) targets.add(new OrderedTarget(rl, best));
            }
        }
        if (!reviewDeferred && (snapshot.getComponent() != null || snapshot.getPackage() != null
                || "com.google.android.c2dm.intent.RECEIVE".equals(snapshot.getAction())
                || "com.google.android.c2dm.intent.REGISTRATION".equals(snapshot.getAction()))) {
            synchronized (mPm) {
            for (ResolveInfo ri : mPm.receivers(snapshot, resolvedType,
                    PackageManager.GET_META_DATA | PackageManager.GET_SHARED_LIBRARY_FILES)) {
                ActivityInfo info = ri.activityInfo;
                ApkPackage owner = mPm.get(info.packageName);
                if (owner != null && !mPm.permissions().isReviewRequired(owner)
                        && componentAllowed(origin, info.packageName, info.exported, info.permission)
                        && receiverPermissions(info.packageName, required, excluded, excludedPackages)) {
                    targets.add(new OrderedTarget(info, owner, ri.priority));
                }
            }
            }
        }
        if (targets.size() > MAX_ORDERED_TARGETS) throw new IllegalStateException("Too many acknowledged broadcast receivers");
        targets.sort((a, b) -> Integer.compare(b.priority, a.priority)); // stable for equal priorities
        long bytes = orderedCharge(intentBytes + filterBytes, resultBytes, targets.size(), ordered);
        OrderedBroadcast chain = new OrderedBroadcast(snapshot, resolvedType, origin,
                mPm.get(origin.packageName), app, targets, required, excluded, excludedPackages,
                ordered, resultTo, resultCode, resultData, extras, bytes);
        synchronized (this) {
            if (!origin.acceptance.getAsBoolean()) return ActivityManager.START_CANCELED;
            int owned = 0;
            long ownedBytes = 0, allBytes = 0;
            for (OrderedBroadcast pending : mOrdered) {
                allBytes += pending.bytes;
                if (pending.sender.packageName.equals(origin.packageName)) {
                    owned++;
                    ownedBytes += pending.bytes;
                }
            }
            // The shared limits never refuse the system: apps filling them must not make
            // the system's own acknowledged sends fail.
            boolean shared = !origin.system;
            if (shared && (mOrdered.size() >= MAX_ORDERED || allBytes + bytes > MAX_ORDERED_BYTES)
                    || owned >= MAX_ORDERED_PER_SENDER
                    || ownedBytes + bytes > MAX_ORDERED_BYTES_PER_SENDER) {
                throw new IllegalStateException("Acknowledged broadcast queue is full");
            }
            mOrdered.add(chain);
        }
        pumpOrdered();
        return ActivityManager.BROADCAST_SUCCESS;
    }

    /**
     * The most a pending send can retain: its intent, its receivers, and its results. A
     * receiver of an ordered send may replace the results (finishReceiver) while later
     * receivers still wait, so a send with more than one receiver is charged the largest
     * results up front; with one receiver the send completes when that receiver finishes.
     */
    private static long orderedCharge(long intentBytes, long resultBytes, int targets, boolean ordered) {
        long results = ordered && targets > 1 ? Math.max(resultBytes, MAX_RESULT_BYTES) : resultBytes;
        return intentBytes + results + targets * ORDERED_TARGET_BYTES;
    }

    /** Retained UTF-16 string payload, with a per-string allowance for its object. */
    private static long stringBytes(String... values) {
        if (values == null) return 0;
        long bytes = 0;
        for (String value : values) bytes += 64 + (value == null ? 0 : 2L * value.length());
        return bytes;
    }

    /**
     * Guarded by this. A send's overall deadline runs from its first delivery, not from its
     * enqueue, and grows with its receivers, as in AOSP's legacy queue (2 × timeout ×
     * receivers): a send waiting behind others to a busy receiver has not started, and
     * each of its receivers may wait its turn. Each delivery keeps its own receiver
     * timeout, so a queue still drains past a receiver that never finishes.
     */
    private void armOrderedDeadline(OrderedBroadcast chain) {
        if (chain.deadline != null || chain.finalizing) return;
        long budget = (mReceiverTimeoutMillis >= MAX_ORDERED_MILLIS / 4
                ? MAX_ORDERED_MILLIS : mReceiverTimeoutMillis * 4) * Math.max(1, chain.targets.size());
        chain.deadline = mTimeouts.schedule(() -> expireOrdered(chain), budget, TimeUnit.MILLISECONDS);
    }

    private static String[] copy(String[] source) {
        if (source == null) return null;
        if (source.length > 128) throw new IllegalArgumentException("Broadcast filter array too large");
        return source.clone();
    }

    private static Bundle resultExtras(Bundle source) {
        if (source == null) return null;
        Bundle copy = new Bundle(source);
        if (copy.hasFileDescriptors()) throw new IllegalArgumentException("Broadcast results cannot contain descriptors");
        copy.setAllowFds(false);
        Parcel parcel = Parcel.obtain();
        try {
            parcel.writeBundle(copy);
            if (parcel.dataSize() > 256 * 1024) throw new IllegalArgumentException("Broadcast result extras too large");
        } finally { parcel.recycle(); }
        return copy;
    }

    /** Rejects a payload that cannot be queued; returns its parceled size. */
    private static int boundedIntent(Intent intent) {
        Parcel parcel = Parcel.obtain();
        try {
            intent.writeToParcel(parcel, 0);
            if (parcel.hasFileDescriptors() || parcel.dataSize() > 512 * 1024) {
                throw new IllegalArgumentException("Broadcast payload is unsupported or too large");
            }
            return parcel.dataSize();
        } finally { parcel.recycle(); }
    }

    /** The parceled size of an already validated result bundle (0 without one). */
    private static int parcelSize(Bundle bundle) {
        if (bundle == null) return 0;
        Parcel parcel = Parcel.obtain();
        try {
            parcel.writeBundle(bundle);
            return parcel.dataSize();
        } finally { parcel.recycle(); }
    }

    private void validateBroadcastSender(Sender sender, Intent intent) {
        if (!sender.system && mPm.isProtectedBroadcast(intent.getAction())) {
            throw new SecurityException("Only the system can send a protected broadcast");
        }
        enforcePushSender(sender, intent);
    }

    /** Guarded by this; reservations sharing the framework's app-thread finish token. */
    private boolean legacyActive(ActivityTaskManagerService.ProcessRecord app) {
        for (ManifestDelivery delivery : mManifest) {
            if (delivery.app == app && delivery.dispatched) return true;
        }
        return false;
    }

    private boolean olderLegacy(ActivityTaskManagerService.ProcessRecord app, long sequence) {
        for (ManifestDelivery delivery : mManifest) {
            if (delivery.app == app && delivery.sequence < sequence) return true;
        }
        return false;
    }

    private OrderedDelivery firstOrdered(ActivityTaskManagerService.ProcessRecord app) {
        OrderedDelivery first = null;
        for (OrderedBroadcast chain : mOrdered) {
            OrderedDelivery delivery = chain.active;
            if (delivery != null && delivery.app == app && !delivery.finished
                    && (first == null || delivery.sequence < first.sequence)) first = delivery;
        }
        return first;
    }

    private boolean senderCurrent(OrderedBroadcast chain) {
        if (!chain.sender.lifetime.getAsBoolean()) return false;
        if (!chain.sender.system && (chain.senderCode == null
                || mPm.get(chain.sender.packageName) != chain.senderCode)) return false;
        ActivityTaskManagerService.ProcessRecord app = chain.senderApp;
        return app == null || !app.exiting && mAtm.callerProcess(app.pid) == app;
    }

    /** Recheck permissions and code identity at dispatch, after any asynchronous wait. */
    private boolean targetCurrent(OrderedBroadcast chain, OrderedTarget target) {
        if (!chain.sender.lifetime.getAsBoolean() || target.owner == null
                || mPm.get(target.packageName()) != target.owner || mPm.isRemovalPending(target.packageName())
                || mPm.permissions().isReviewRequired(target.owner)
                || !receiverPermissions(target.packageName(), chain.required,
                        chain.excluded, chain.excludedPackages)) return false;
        if (target.registered != null) {
            ReceiverList rl = target.registered;
            return mRegistered.get(rl.receiver.asBinder()) == rl && !rl.app.exiting
                    && mAtm.callerProcess(rl.app.pid) == rl.app
                    && !mTimedOut.contains(rl.app)
                    && registeredAllowed(chain.sender, rl, target.filter);
        }
        ActivityInfo fresh = mPm.getReceiverInfo(new android.content.ComponentName(
                target.info.packageName, target.info.name), PackageManager.GET_META_DATA, 0);
        return fresh != null && fresh.enabled && fresh.applicationInfo != null
                && fresh.applicationInfo.enabled && componentAllowed(chain.sender,
                        fresh.packageName, fresh.exported, fresh.permission);
    }

    /** Guarded by this. All external work is returned as an action and runs without the lock. */
    private Runnable nextOrderedAction() {
        for (OrderedBroadcast chain : new ArrayList<>(mOrdered)) {
            if (chain.finalizing) continue;
            if (!senderCurrent(chain)) chain.expired = true;
            if (chain.expired || chain.aborted) {
                if (chain.active != null && !chain.active.dispatched) completeOrdered(chain.active);
                chain.next = chain.targets.size();
            }
            while (chain.active == null && chain.next < chain.targets.size()) {
                OrderedTarget target = chain.targets.get(chain.next++);
                if (!targetCurrent(chain, target)) continue;
                chain.active = new OrderedDelivery(chain, target, ++mNextReservation);
            }
            if (chain.active == null) {
                chain.finalizing = true;
                return () -> finishOrdered(chain);
            }
            OrderedDelivery delivery = chain.active;
            if (delivery.dispatched) continue; // only finish/death/timeout may release an acknowledged slot
            // A manifest receiver whose process is busy waits without the costly recheck
            // (a fresh receiver lookup): dispatchOrdered rechecks it once it can run, so a
            // deep queue does not repeat that lookup for every pending send on each pump.
            if (delivery.target.registered == null && delivery.app != null && delivery.app.ready
                    && (mOrderedActive.containsKey(delivery.app) || legacyActive(delivery.app))) continue;
            if (!targetCurrent(chain, delivery.target)) {
                completeOrdered(delivery);
                return () -> { }; // continue draining without recursive dispatch
            }
            if (delivery.app == null || !delivery.app.ready) {
                if (delivery.starting) continue;
                delivery.starting = true;
                armOrderedDeadline(chain);
                armOrderedTimeout(delivery);
                return () -> startOrderedProcess(delivery);
            }
            if (delivery.app.exiting || mTimedOut.contains(delivery.app)
                    || mAtm.callerProcess(delivery.app.pid) != delivery.app) continue;
            if (mOrderedActive.containsKey(delivery.app) || legacyActive(delivery.app)
                    || firstOrdered(delivery.app) != delivery
                    || olderLegacy(delivery.app, delivery.sequence)) continue;
            delivery.dispatched = true;
            mOrderedActive.put(delivery.app, delivery);
            armOrderedDeadline(chain);
            armOrderedTimeout(delivery);
            return () -> dispatchOrdered(delivery);
        }
        return null;
    }

    /** A trampoline permits immediate finish/reentrant sends without growing the Java stack. */
    private void pumpOrdered() {
        synchronized (this) {
            if (mOrderedPumping) return;
            mOrderedPumping = true;
        }
        boolean released = false;
        try {
            while (true) {
                Runnable action;
                synchronized (this) {
                    action = nextOrderedAction();
                    if (action == null) { mOrderedPumping = false; released = true; return; }
                }
                long identity = Binder.clearCallingIdentity();
                try { action.run(); }
                finally { Binder.restoreCallingIdentity(identity); }
            }
        } finally {
            if (!released) synchronized (this) { mOrderedPumping = false; }
        }
    }

    private void startOrderedProcess(OrderedDelivery delivery) {
        try {
            if (!senderCurrent(delivery.chain)) {
                synchronized (this) { completeOrdered(delivery); }
                pumpOrdered();
                return;
            }
            ActivityInfo info = delivery.target.info;
            String pkg = delivery.target.packageName();
            String processName = info != null ? info.processName : delivery.target.registered.app.processName;
            mAtm.withProcess(delivery.target.owner, info == null ? null : info.name, ApkPackage.ComponentKind.RECEIVER, processName,
                    "acknowledged broadcast to " + pkg, app -> {
                        synchronized (BroadcastController.this) {
                            if (delivery.finished || delivery.chain.active != delivery) return;
                            if (!senderCurrent(delivery.chain) || app.exiting || mTimedOut.contains(app)
                                    || delivery.target.registered != null
                                        && delivery.target.registered.app != app
                                    || !targetCurrent(delivery.chain, delivery.target)) {
                                completeOrdered(delivery);
                            } else {
                                delivery.app = app;
                                if (delivery.timeout != null) delivery.timeout.cancel(false);
                                delivery.timeout = null;
                                ++delivery.timeoutGeneration;
                            }
                        }
                        pumpOrdered();
                        maybeExitCurrent(app);
                    }, () -> {
                        synchronized (BroadcastController.this) {
                            if (!delivery.dispatched) completeOrdered(delivery);
                        }
                        pumpOrdered();
                    });
        } catch (RuntimeException failed) {
            synchronized (this) { completeOrdered(delivery); }
            SystemServer.log("acknowledged broadcast process unavailable: " + failed.getClass().getSimpleName());
            pumpOrdered();
        }
    }

    private void dispatchOrdered(OrderedDelivery delivery) {
        OrderedBroadcast chain = delivery.chain;
        ActivityTaskManagerService.ProcessRecord app = delivery.app;
        Intent intent = new Intent(chain.intent);
        Bundle extras;
        int code;
        String data;
        synchronized (this) {
            if (delivery.finished || chain.active != delivery) return;
            if (!senderCurrent(chain) || !targetCurrent(chain, delivery.target)) {
                completeOrdered(delivery);
                return;
            }
            code = chain.resultCode; data = chain.resultData;
            extras = resultExtras(chain.resultExtras);
        }
        try {
            synchronized (this) {
                if (!senderCurrent(chain) || !targetCurrent(chain, delivery.target)) {
                    completeOrdered(delivery);
                    return;
                }
            }
            if (delivery.target.registered != null) {
                app.thread.scheduleRegisteredReceiver(delivery.target.registered.receiver, intent,
                        code, data, extras, chain.ordered, false, false /* must acknowledge */,
                        0, ActivityManager.PROCESS_STATE_RECEIVER, chain.sender.uid, chain.sender.packageName);
            } else {
                ActivityInfo info = delivery.target.info;
                intent.setComponent(new android.content.ComponentName(info.packageName, info.name));
                app.thread.scheduleReceiver(intent, info, CompatibilityInfo.DEFAULT_COMPATIBILITY_INFO,
                        code, data, extras, chain.ordered, false /* must acknowledge */, 0,
                        ActivityManager.PROCESS_STATE_RECEIVER, chain.sender.uid, chain.sender.packageName);
            }
        } catch (RemoteException | RuntimeException failed) {
            boolean retire = false;
            synchronized (this) {
                if (!delivery.finished) {
                    mTimedOut.add(app);
                    completeOrdered(delivery);
                    retire = true;
                }
            }
            SystemServer.log("acknowledged broadcast delivery failed: " + failed.getClass().getSimpleName());
            if (retire) retireTimedOut(app);
            if (!retire) { scheduleNext(app); maybeExitCurrent(app); }
        }
    }

    /** Guarded by this. Completion is idempotent for timeout/death/dispatch races. */
    private void completeOrdered(OrderedDelivery delivery) {
        if (delivery.finished) return;
        delivery.finished = true;
        ++delivery.timeoutGeneration;
        if (delivery.timeout != null) delivery.timeout.cancel(false);
        delivery.timeout = null;
        if (delivery.app != null) mOrderedActive.remove(delivery.app, delivery);
        if (delivery.chain.active == delivery) delivery.chain.active = null;
    }

    /** Guarded by this. A cold process and every active acknowledged receiver are bounded. */
    private void armOrderedTimeout(OrderedDelivery delivery) {
        if (delivery.timeout != null) delivery.timeout.cancel(false);
        long generation = ++delivery.timeoutGeneration;
        delivery.timeout = mTimeouts.schedule(() -> expireOrderedDelivery(delivery, generation),
                mReceiverTimeoutMillis, TimeUnit.MILLISECONDS);
    }

    private void retireTimedOut(ActivityTaskManagerService.ProcessRecord app) {
        if (app == null) return;
        synchronized (this) {
            mTimedOut.add(app);
            for (ManifestDelivery legacy : new ArrayList<>(mManifest)) {
                if (legacy.app == app) removeDelivery(legacy);
            }
            for (OrderedBroadcast chain : mOrdered) {
                if (chain.active != null && chain.active.app == app) completeOrdered(chain.active);
            }
        }
        mAtm.receiverTimedOut(app);
    }

    private void expireOrderedDelivery(OrderedDelivery delivery, long generation) {
        ActivityTaskManagerService.ProcessRecord retire;
        synchronized (this) {
            if (delivery.finished || delivery.chain.active != delivery
                    || delivery.timeoutGeneration != generation) return;
            retire = delivery.dispatched ? delivery.app : null;
            if (retire != null) mTimedOut.add(retire);
            completeOrdered(delivery);
        }
        retireTimedOut(retire); // no late app-thread completion can consume a newer generation
        pumpOrdered();
        if (retire == null && delivery.app != null) {
            scheduleNext(delivery.app); maybeExitCurrent(delivery.app);
        }
    }

    private void expireOrdered(OrderedBroadcast chain) {
        ActivityTaskManagerService.ProcessRecord retire = null;
        synchronized (this) {
            if (!mOrdered.contains(chain) || chain.finalizing) return;
            chain.expired = true;
            if (chain.active != null) {
                if (chain.active.dispatched) retire = chain.active.app;
                if (retire != null) mTimedOut.add(retire);
                completeOrdered(chain.active);
            }
        }
        retireTimedOut(retire);
        pumpOrdered();
    }

    private void finishOrdered(OrderedBroadcast chain) {
        IIntentReceiver result;
        boolean valid;
        synchronized (this) { result = chain.resultTo; valid = senderCurrent(chain); }
        try {
            if (result != null && valid && senderCurrent(chain)) {
                if (chain.senderApp != null) {
                    // AOSP's final callback is not itself ordered and needs no finish acknowledgement.
                    chain.senderApp.thread.scheduleRegisteredReceiver(result, new Intent(chain.intent),
                            chain.resultCode, chain.resultData, resultExtras(chain.resultExtras), false,
                            false, true, 0, ActivityManager.PROCESS_STATE_RECEIVER,
                            chain.sender.uid, chain.sender.packageName);
                } else {
                    // Only trusted local/host senders may omit an attached application thread.
                    result.performReceive(new Intent(chain.intent), chain.resultCode, chain.resultData,
                            resultExtras(chain.resultExtras), false, false, 0);
                }
            }
        } catch (RemoteException | RuntimeException failed) {
            SystemServer.log("broadcast final result unavailable: " + failed.getClass().getSimpleName());
        } finally {
            synchronized (this) {
                chain.resultTo = null;
                if (chain.deadline != null) chain.deadline.cancel(false);
                mOrdered.remove(chain);
            }
            maybeExitCurrent(chain.senderApp);
        }
    }

    private void maybeExitCurrent(ActivityTaskManagerService.ProcessRecord app) {
        if (app != null && mAtm.callerProcess(app.pid) == app) mAtm.maybeExit(app);
    }

    /** System-server receivers of implicit broadcasts, by action (MediaProvider's MediaReceiver). */
    private final Map<String, List<java.util.function.Consumer<Intent>>> mSystemReceivers =
            new java.util.concurrent.ConcurrentHashMap<>();

    void addSystemReceiver(String action, java.util.function.Consumer<Intent> receiver) {
        mSystemReceivers.computeIfAbsent(java.util.Objects.requireNonNull(action),
                ignored -> new java.util.concurrent.CopyOnWriteArrayList<>())
                .add(java.util.Objects.requireNonNull(receiver));
    }

    /** Hands an implicit, package-less broadcast to the system receivers of its action. */
    private void deliverToSystemReceivers(Intent intent) {
        if (intent.getComponent() != null || intent.getPackage() != null) return;
        String action = intent.getAction();
        if (action == null) return;
        List<java.util.function.Consumer<Intent>> receivers = mSystemReceivers.get(action);
        if (receivers == null) return;
        for (java.util.function.Consumer<Intent> receiver : receivers) {
            try {
                receiver.accept(new Intent(intent));
            } catch (RuntimeException e) {
                SystemServer.log("system receiver for " + intent.getAction() + " failed: " + e);
            }
        }
    }

    BroadcastController(ActivityTaskManagerService atm, PackageManagerService pm) {
        this(atm, pm, RECEIVER_TIMEOUT_MS);
    }

    /** A short deadline can be injected by the offline lifecycle regression. */
    BroadcastController(ActivityTaskManagerService atm, PackageManagerService pm, long timeoutMillis) {
        if (timeoutMillis <= 0) throw new IllegalArgumentException("Invalid receiver timeout");
        mAtm = atm;
        mPm = pm;
        mCallers = new CallerIdentity(pm, atm);
        mReceiverTimeoutMillis = timeoutMillis;
        mTimeouts.setRemoveOnCancelPolicy(true);
        DeviceWork.add(this::nextDueElapsed);
    }

    /** Bounded receiver reservations hold shutdown without restarting the idle clock. */
    private synchronized long nextDueElapsed() {
        return mManifest.isEmpty() && mOrdered.isEmpty() ? Long.MAX_VALUE : 0;
    }

    Intent registerReceiver(IApplicationThread caller, String callerPackage,
            IIntentReceiver receiver, IntentFilter filter, int callingPid) {
        return registerReceiver(caller, callerPackage, receiver, filter, callingPid, null, 0);
    }

    Intent registerReceiver(IApplicationThread caller, String callerPackage,
            IIntentReceiver receiver, IntentFilter filter, int callingPid,
            String requiredPermission, int flags) {
        if (filter == null) throw new IllegalArgumentException("Missing receiver filter");
        Sender sender = sender(callerPackage, callingPid);
        ActivityTaskManagerService.ProcessRecord app = mAtm.callerProcess(callingPid);
        if (!mCallers.isSystem()) {
            if (app == null || caller == null || !caller.asBinder().equals(app.thread.asBinder())) {
                throw new SecurityException("Receiver registration requires the caller's application thread");
            }
        }
        // A query for sticky broadcasts (devsvc: the system's, StickyBroadcasts).
        flags = receiverExportFlags(receiver, filter, flags, sender.uid);
        ApkPackage receiverCode = mPm.get(sender.packageName);
        if (receiverCode != null && mPm.permissions().isReviewRequired(receiverCode)) return null;
        if (receiver == null) return StickyBroadcasts.match(filter);
        if (app == null) {
            SystemServer.log("registerReceiver from pid " + callingPid
                    + ": not an attached process");
            return null;
        }
        synchronized (this) {
            // Filtering and catalog loading may race process death or package replacement.
            // Check under the same lock as processDied's removal, before publishing state.
            if (!sender.acceptance.getAsBoolean() || app.exiting
                    || mPm.permissions().isReviewRequired(receiverCode)
                    || mAtm.callerProcess(callingPid) != app) return null;
            ReceiverList rl = mRegistered.get(receiver.asBinder());
            if (rl == null) {
                rl = new ReceiverList(receiver, app, sender.packageName, mPm.get(sender.packageName));
                mRegistered.put(receiver.asBinder(), rl);
            } else if (rl.app != app || !java.util.Objects.equals(rl.packageName, sender.packageName)) {
                throw new SecurityException("Receiver Binder belongs to another application");
            }
            rl.filters.add(new ReceiverFilter(filter, requiredPermission, flags));
            StickyBroadcasts.receiverRegistered(rl, filter);
        }
        StringBuilder actions = new StringBuilder();
        for (int i = 0; i < filter.countActions(); i++) {
            if (i > 0) actions.append(", ");
            actions.append(filter.getAction(i));
        }
        SystemServer.log("registerReceiver from " + callerPackage + ": " + actions);
        // A sticky broadcast the filter matches is returned and delivered (devsvc).
        Intent sticky = StickyBroadcasts.match(filter);
        if (mPm.permissions().isReviewRequired(receiverCode)) return null;
        if (sticky != null) {
            try {
                app.thread.scheduleRegisteredReceiver(receiver, sticky,
                        android.app.Activity.RESULT_OK, null, null, false /* ordered */,
                        true /* sticky */, true /* assumeDelivered */, 0,
                        ActivityManager.PROCESS_STATE_TOP, Process.myUid(), "android");
            } catch (RemoteException e) {
                SystemServer.log("scheduleRegisteredReceiver (sticky): " + e);
            }
        }
        return sticky;
    }

    /** Android 16 BroadcastController, change 161145287 (enabled since target SDK 34). */
    private int receiverExportFlags(IIntentReceiver receiver, IntentFilter filter, int flags, int uid) {
        if ((flags & Context.RECEIVER_EXPORTED) != 0 && (flags & Context.RECEIVER_NOT_EXPORTED) != 0) {
            throw new IllegalArgumentException("Conflicting receiver export flags");
        }
        // CompatChanges.isChangeEnabled(change, uid) requires the change to be enabled
        // for every package sharing the UID. Gesher has no runtime compat overrides.
        // PlatformCompat defaults this non-disabled change to enabled for an empty UID.
        boolean requireExplicit = true;
        for (ApkPackage pkg : mPm.packages()) {
            if (pkg.uid() != uid) continue;
            if (pkg.parsed.getTargetSdkVersion() < 34) {
                requireExplicit = false;
                break;
            }
        }
        if (requireExplicit && (flags & Context.RECEIVER_VISIBLE_TO_INSTANT_APPS) != 0
                && (flags & Context.RECEIVER_NOT_EXPORTED) != 0) {
            throw new IllegalArgumentException("A non-exported receiver cannot be visible to instant apps");
        }
        // Android starts from true and clears it for any unprotected action, so a
        // filter without actions (it matches no broadcast) needs no explicit flag.
        boolean onlyProtected = true;
        for (int i = 0; onlyProtected && i < filter.countActions(); i++) {
            // A failed catalog denies unknown senders, but cannot prove this exemption.
            onlyProtected = mPm.permissions().isKnownProtectedBroadcast(filter.getAction(i));
        }
        boolean explicit = (flags & (Context.RECEIVER_EXPORTED | Context.RECEIVER_NOT_EXPORTED)) != 0;
        if (!onlyProtected) {
            if (receiver == null && !explicit) {
                flags |= Context.RECEIVER_EXPORTED;
            } else if (requireExplicit && !explicit) {
                throw new SecurityException("Specify RECEIVER_EXPORTED or RECEIVER_NOT_EXPORTED for non-system broadcasts");
            } else if (!requireExplicit && (flags & Context.RECEIVER_NOT_EXPORTED) == 0) {
                flags |= Context.RECEIVER_EXPORTED;
            }
        } else if ((flags & Context.RECEIVER_NOT_EXPORTED) == 0) {
            flags |= Context.RECEIVER_EXPORTED;
        }
        return flags;
    }

    void unregisterReceiver(IIntentReceiver receiver) {
        ReceiverList rl;
        synchronized (this) {
            rl = mRegistered.get(receiver.asBinder());
            if (rl != null && !mCallers.isSystem() && rl.app.pid != Binder.getCallingPid()) {
                throw new SecurityException("Cannot unregister another application's receiver");
            }
            mRegistered.remove(receiver.asBinder());
            if (rl != null) StickyBroadcasts.receiverUnregistered(rl);
        }
        if (rl != null) SystemServer.log("unregisterReceiver of " + rl.packageName);
        pumpOrdered();
    }

    int broadcastIntent(Intent intent, String resolvedType, String callingPackage,
            int callingPid) {
        return broadcastIntent(intent, resolvedType, callingPackage, callingPid, null, null, null);
    }

    int broadcastIntent(Intent intent, String resolvedType, String callingPackage,
            int callingPid, String[] requiredPermissions, String[] excludePermissions,
            String[] excludePackages) {
        return broadcastIntent(intent, resolvedType, callingPackage, callingPid,
                requiredPermissions, excludePermissions, excludePackages, () -> true);
    }

    int broadcastIntent(Intent intent, String resolvedType, String callingPackage,
            int callingPid, String[] requiredPermissions, String[] excludePermissions,
            String[] excludePackages, BooleanSupplier lifetime) {
        if (!lifetime.getAsBoolean()) return ActivityManager.START_CANCELED;
        if (intent == null) throw new IllegalArgumentException("Missing broadcast intent");
        return broadcastIntent(intent, resolvedType, sender(callingPackage, callingPid, lifetime),
                requiredPermissions, excludePermissions, excludePackages);
    }

    private int broadcastIntent(Intent intent, String resolvedType, Sender sender,
            String[] requiredPermissions, String[] excludePermissions, String[] excludePackages) {
        if (intent == null) throw new IllegalArgumentException("Missing broadcast intent");
        intent = new Intent(intent);
        validateBroadcastSender(sender, intent);
        deliverToSystemReceivers(intent);
        boolean reviewDeferred = deferExplicitReceiverReview(intent, resolvedType, sender,
                requiredPermissions, excludePermissions, excludePackages);
        String callingPackage = sender.packageName;
        // Registered receivers: implicit broadcasts only.
        List<ReceiverList> registered = new ArrayList<>();
        if (intent.getComponent() == null) {
            String type = resolvedType != null ? resolvedType : intent.getType();
            synchronized (this) {
                for (ReceiverList rl : mRegistered.values()) {
                    if (intent.getPackage() != null && !intent.getPackage().equals(rl.packageName)) {
                        continue;
                    }
                    if (!receiverPermissions(rl.packageName, requiredPermissions,
                            excludePermissions, excludePackages)) continue;
                    for (ReceiverFilter registeredFilter : rl.filters) {
                        if (!registeredAllowed(sender, rl, registeredFilter)) continue;
                        // Android's receiver resolver offers only indexed filters to match.
                        if (ResolverCandidates.isCandidate(registeredFilter.filter, intent.getAction(),
                                type, intent.getScheme())
                                && registeredFilter.filter.match(intent.getAction(), type,
                                intent.getScheme(), intent.getData(), intent.getCategories(), "gesher") >= 0) {
                            registered.add(rl);
                            break;
                        }
                    }
                }
            }
        }
        // Manifest receivers: explicit, or implicit to a package, or C2DM/FCM push actions.
        List<ManifestDelivery> manifest = new ArrayList<>();
        if (!reviewDeferred && (intent.getComponent() != null || intent.getPackage() != null
                || "com.google.android.c2dm.intent.RECEIVE".equals(intent.getAction())
                || "com.google.android.c2dm.intent.REGISTRATION".equals(intent.getAction()))) {
            synchronized (mPm) {
            for (ResolveInfo ri : mPm.receivers(intent, resolvedType,
                    PackageManager.GET_META_DATA | PackageManager.GET_SHARED_LIBRARY_FILES)) {
                ActivityInfo info = ri.activityInfo;
                ApkPackage owner = mPm.get(info.packageName);
                if (owner != null && !mPm.permissions().isReviewRequired(owner)
                        && componentAllowed(sender, info.packageName, info.exported, info.permission)
                        && receiverPermissions(info.packageName, requiredPermissions,
                                excludePermissions, excludePackages)) {
                    manifest.add(new ManifestDelivery(info, intent, owner, sender));
                }
            }
            }
        }
        SystemServer.log("broadcastIntent " + intent.toShortString(false, true, true, false)
                + " from " + callingPackage + ": " + registered.size() + " registered, "
                + manifest.size() + " manifest receiver(s)");
        int sendingUid = sender.uid;
        final String sendingPackage = sender.packageName;
        Map<String, List<ManifestDelivery>> batches = new LinkedHashMap<>();
        synchronized (this) {
            if (!sender.acceptance.getAsBoolean()) return ActivityManager.START_CANCELED;
            registered.removeIf(rl -> mRegistered.get(rl.receiver.asBinder()) != rl || rl.app.exiting
                    || mAtm.callerProcess(rl.app.pid) != rl.app || mTimedOut.contains(rl.app));
            // These callbacks use assumeDelivered, so no finishReceiver keeps them in
            // hasReceivers. Admission still refreshes their normal cached-process grace.
            long now = SystemClock.uptimeMillis();
            for (ReceiverList rl : registered) rl.app.markActive(now);
            // Reserve the whole batch before registered callbacks or withProcess can run
            // synchronously. finishReceiver for a fast first receiver must see the rest.
            for (ManifestDelivery delivery : manifest) {
                if (!deliveryCurrent(delivery)) continue;
                ActivityInfo info = delivery.info;
                delivery.sequence = ++mNextReservation;
                mManifest.add(delivery);
                armTimeout(delivery);
                batches.computeIfAbsent(info.packageName + "\n"
                        + mAtm.componentProcess(info.packageName, info.processName),
                        ignored -> new ArrayList<>()).add(delivery);
            }
        }
        for (ReceiverList rl : registered) {
            if (!sender.lifetime.getAsBoolean()) break;
            if (mPm.get(rl.packageName) != rl.owner || mPm.isRemovalPending(rl.packageName)
                    || mPm.permissions().isReviewRequired(rl.owner)) continue;
            try {
                rl.app.thread.scheduleRegisteredReceiver(rl.receiver, intent,
                        android.app.Activity.RESULT_OK, null /* data */, null /* extras */,
                        false /* ordered */, false /* sticky */, true /* assumeDelivered */,
                        0 /* sendingUser */, ActivityManager.PROCESS_STATE_TOP, sendingUid,
                        sendingPackage);
            } catch (RemoteException e) {
                SystemServer.log("scheduleRegisteredReceiver: " + e);
            }
        }
        for (Map.Entry<String, List<ManifestDelivery>> batch : batches.entrySet()) {
            if (!sender.lifetime.getAsBoolean()) {
                synchronized (this) {
                    for (List<ManifestDelivery> stale : batches.values()) {
                        for (ManifestDelivery delivery : stale) removeDelivery(delivery);
                    }
                }
                return ActivityManager.START_CANCELED;
            }
            long identity = Binder.clearCallingIdentity();
            try {
                for (ManifestDelivery delivery : batch.getValue()) {
                    ActivityInfo target = delivery.info;
                    mAtm.withProcess(delivery.owner, target.name, ApkPackage.ComponentKind.RECEIVER, target.processName,
                            "broadcast to " + target.packageName, app -> {
                        synchronized (BroadcastController.this) {
                            if (!mManifest.contains(delivery)) return;
                            if (app.exiting || mTimedOut.contains(app) || !deliveryCurrent(delivery)) {
                                removeDelivery(delivery);
                            } else {
                                delivery.app = app;
                            }
                        }
                        scheduleNext(app);
                        mAtm.maybeExit(app);
                    }, () -> {
                        synchronized (BroadcastController.this) {
                            if (!delivery.dispatched) removeDelivery(delivery);
                        }
                        pumpOrdered();
                    });
                }
            } catch (RuntimeException failedStart) {
                synchronized (this) {
                    for (ManifestDelivery delivery : batch.getValue()) removeDelivery(delivery);
                }
                throw failedStart;
            } finally { Binder.restoreCallingIdentity(identity); }
        }
        return ActivityManager.BROADCAST_SUCCESS;
    }

    /** AOSP skips pending-review delivery and reissues only an explicit foreground send. */
    private boolean deferExplicitReceiverReview(Intent intent, String resolvedType, Sender sender,
            String[] requiredPermissions, String[] excludePermissions, String[] excludePackages) {
        if (intent.getComponent() == null || !sender.acceptance.getAsBoolean()) return false;
        final ActivityInfo info;
        final ApkPackage owner;
        synchronized (mPm) {
            info = mPm.getReceiverInfo(intent.getComponent(), PackageManager.GET_META_DATA, 0);
            owner = info == null ? null : mPm.get(info.packageName);
        }
        if (owner == null || !mPm.permissions().isReviewRequired(owner)
                || !componentAllowed(sender, info.packageName, info.exported, info.permission)
                || !receiverPermissions(info.packageName, requiredPermissions, excludePermissions, excludePackages)) return false;
        Intent snapshot = new Intent(intent);
        String[] required = copy(requiredPermissions), excluded = copy(excludePermissions),
                excludedPackages = copy(excludePackages);
        // The accepted request retains package authority, never a review worker's UID.
        Sender accepted = new Sender(sender.packageName, sender.uid, sender.system, sender.lifetime);
        mAtm.requestComponentPermissionReview(owner,
                mAtm.componentReviewForeground(sender.uid, sender.system),
                () -> sender.lifetime.getAsBoolean() && mPm.get(info.packageName) == owner
                        && !mPm.isRemovalPending(info.packageName)
                        && owner.componentEnabled(info.name, ApkPackage.ComponentKind.RECEIVER)
                        && componentAllowed(sender, info.packageName, info.exported, info.permission)
                        && receiverPermissions(info.packageName, required, excluded, excludedPackages),
                () -> broadcastIntent(snapshot, resolvedType, accepted, required, excluded, excludedPackages),
                () -> {});
        // The original ordered/result callback completes without a human wait. The
        // post-review delivery is a new send, like AOSP's immutable PendingIntent.
        return true;
    }

    private Sender sender(String claimed, int pid) {
        return sender(claimed, pid, () -> true);
    }

    private Sender sender(String claimed, int pid, BooleanSupplier delegatedLifetime) {
        final int originalPid = Binder.getCallingPid(), uid = Binder.getCallingUid();
        final ActivityTaskManagerService.ProcessRecord app;
        final String originalName;
        final ApkPackage originalCode;
        synchronized (mAtm) {
            app = mAtm.callerProcess(originalPid);
            originalName = app == null ? claimed : app.packageName;
            originalCode = mPm.get(originalName);
        }
        Runnable beforeAuthentication = mBeforeSenderAuthentication;
        if (beforeAuthentication != null) beforeAuthentication.run();
        if (mCallers.isSystem()) {
            // PendingIntent/job dispatch on behalf of an app keeps that app's
            // permissions even when the trusted server cleared transport identity.
            ApkPackage owner = claimed == null ? null : mPm.get(claimed);
            if (owner != null) return new Sender(owner.packageName, owner.uid(), false,
                    () -> delegatedLifetime.getAsBoolean() && mPm.get(owner.packageName) == owner
                            && !mPm.isRemovalPending(owner.packageName));
            if (claimed != null && !"android".equals(claimed)) {
                throw new SecurityException("Unknown broadcast sender package");
            }
            return new Sender("android", Process.SYSTEM_UID, true,
                    () -> delegatedLifetime.getAsBoolean() && !mPm.isRemovalPending("android"));
        }
        if (pid != originalPid) throw new SecurityException("Forged broadcast sender PID");
        String actual = mCallers.requirePackage(claimed);
        if (app == null || !actual.equals(originalName) || app.uid != uid
                || originalCode == null || originalCode.uid() != uid) {
            throw new SecurityException("Broadcast caller generation is unrecognized");
        }
        BooleanSupplier lifetime = () -> delegatedLifetime.getAsBoolean()
                && mPm.get(actual) == originalCode && !mPm.isRemovalPending(actual);
        // Caller liveness gates acceptance; accepted nonordered receiver work keeps
        // only package authority, independent of normal exit or later PID reuse.
        BooleanSupplier acceptance = () -> lifetime.getAsBoolean()
                && mAtm.callerProcess(originalPid) == app && !app.exiting;
        if (!acceptance.getAsBoolean()) throw new SecurityException("Broadcast caller retired during authentication");
        return new Sender(actual, uid, false, lifetime, acceptance);
    }

    private boolean componentAllowed(Sender sender, String owner, boolean exported, String permission) {
        if (!sender.lifetime.getAsBoolean()) return false;
        if (sender.system || owner.equals(sender.packageName)) return true;
        return exported && (permission == null || permission.isEmpty()
                || mPm.permissions().checkPermission(sender.packageName, permission) == PackageManager.PERMISSION_GRANTED);
    }

    /** Dynamic export admission and sender permission are separate AOSP checks. */
    private boolean registeredAllowed(Sender sender, ReceiverList receiver, ReceiverFilter filter) {
        if (!sender.lifetime.getAsBoolean() || receiver.owner == null
                || mPm.get(receiver.packageName) != receiver.owner
                || mPm.isRemovalPending(receiver.packageName)
                || mPm.permissions().isReviewRequired(receiver.owner)) return false;
        if (sender.system) return true;
        if (!filter.exported && sender.uid != receiver.owner.uid()) return false;
        return filter.permission == null || mPm.checkUidPermission(filter.permission, sender.uid)
                == PackageManager.PERMISSION_GRANTED;
    }

    private void enforcePushSender(Sender sender, Intent intent) {
        String action = intent.getAction();
        if (sender.system || (!"com.google.android.c2dm.intent.RECEIVE".equals(action)
                && !"com.google.android.c2dm.intent.REGISTRATION".equals(action))) return;
        String target = intent.getComponent() == null ? intent.getPackage()
                : intent.getComponent().getPackageName();
        // Sending only to one's own package cannot forge another app's FCM delivery.
        if (sender.packageName.equals(target)) return;
        if (mPm.permissions().checkPermission(sender.packageName,
                "com.google.android.c2dm.permission.SEND") != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("C2DM broadcast requires the SEND permission");
        }
    }

    private boolean receiverPermissions(String pkg, String[] required, String[] excluded,
            String[] excludedPackages) {
        if (excludedPackages != null) for (String excludedPackage : excludedPackages) {
            if (pkg.equals(excludedPackage)) return false;
        }
        if (required != null) for (String permission : required) {
            if (permission != null && mPm.permissions().checkPermission(pkg, permission)
                    != PackageManager.PERMISSION_GRANTED) return false;
        }
        if (excluded != null) for (String permission : excluded) {
            if (permission != null && mPm.permissions().checkPermission(pkg, permission)
                    == PackageManager.PERMISSION_GRANTED) return false;
        }
        return true;
    }

    void finishReceiver(IBinder who, int resultCode, String resultData, Bundle map,
            boolean abortBroadcast, int flags) {
        ActivityTaskManagerService.ProcessRecord app = mAtm.callerProcess(Binder.getCallingPid());
        if (app == null || !app.ready || app.exiting || app.packageName == null
                || app.uid != Binder.getCallingUid() || who == null
                || !who.equals(app.thread.asBinder())) {
            throw new SecurityException("Receiver completion requires its attached PID and application thread");
        }
        synchronized (this) {
            if (mTimedOut.contains(app)) throw new SecurityException("Receiver process generation timed out");
            OrderedDelivery ordered = mOrderedActive.get(app);
            if (ordered != null) {
                // Android accepts the active receiver's result even when package
                // cleanup removed subsequent pending deliveries while it ran.
                if (ordered.chain.ordered) {
                    if (resultData != null && resultData.length() > 65536) {
                        throw new IllegalArgumentException("Broadcast result data too large");
                    }
                    Bundle extras = resultExtras(map);
                    ordered.chain.resultCode = resultCode;
                    ordered.chain.resultData = resultData;
                    ordered.chain.resultExtras = extras;
                    ordered.chain.aborted = abortBroadcast && (ordered.chain.intent.getFlags()
                            & Intent.FLAG_RECEIVER_NO_ABORT) == 0;
                }
                completeOrdered(ordered);
            } else {
            // ActivityThread uses its application-thread Binder for every manifest receiver.
            // Only one may be dispatched per process, so an async finish is unambiguous.
            for (ManifestDelivery delivery : mManifest) {
                if (delivery.app == app && delivery.dispatched) {
                    removeDelivery(delivery);
                    break;
                }
            }
            }
        }
        long identity = Binder.clearCallingIdentity();
        try {
            pumpOrdered();
            scheduleNext(app);
            mAtm.maybeExit(app);
        } finally { Binder.restoreCallingIdentity(identity); }
    }

    /** Whether queued or currently executing manifest work keeps this process alive. */
    synchronized boolean hasReceivers(ActivityTaskManagerService.ProcessRecord app) {
        for (ManifestDelivery delivery : mManifest) {
            if (delivery.app == app || (delivery.app == null
                    && delivery.info.packageName.equals(app.packageName))) return true;
        }
        for (OrderedBroadcast chain : mOrdered) {
            if (chain.senderApp == app) return true;
            if (chain.active != null && chain.active.app == app) return true;
            for (int i = chain.next; i < chain.targets.size(); i++) {
                OrderedTarget target = chain.targets.get(i);
                if (target.registered != null ? target.registered.app == app
                        : target.packageName().equals(app.packageName)
                            && mAtm.componentProcess(target.info.packageName, target.info.processName)
                                    .equals(app.processName)) return true;
            }
            if (chain.active != null && chain.active.app == null && chain.active.target.info != null
                    && chain.active.target.packageName().equals(app.packageName)
                    && mAtm.componentProcess(chain.active.target.info.packageName,
                            chain.active.target.info.processName).equals(app.processName)) return true;
        }
        return false;
    }

    /** Guarded by this. Pending starts and active receivers both have bounded lifetimes. */
    private void armTimeout(ManifestDelivery delivery) {
        if (delivery.timeout != null) delivery.timeout.cancel(false);
        long generation = ++delivery.timeoutGeneration;
        delivery.timeout = mTimeouts.schedule(() -> expire(delivery, generation),
                mReceiverTimeoutMillis, TimeUnit.MILLISECONDS);
    }

    /** Guarded by this. */
    private boolean removeDelivery(ManifestDelivery delivery) {
        if (!mManifest.remove(delivery)) return false;
        if (delivery.timeout != null) delivery.timeout.cancel(false);
        delivery.timeout = null;
        return true;
    }

    private void expire(ManifestDelivery delivery, long generation) {
        ActivityTaskManagerService.ProcessRecord app;
        boolean active;
        synchronized (this) {
            if (delivery.timeoutGeneration != generation) return;
            if (!removeDelivery(delivery)) return;
            app = delivery.app;
            active = app != null && delivery.dispatched;
            if (active) {
                // A late finish carries only the application-thread token. It must
                // never consume a later delivery, so retire the entire process generation.
                mTimedOut.add(app);
                for (ManifestDelivery queued : new ArrayList<>(mManifest)) {
                    if (queued.app == app) removeDelivery(queued);
                }
            }
        }
        SystemServer.log("manifest receiver timed out: " + delivery.info.packageName + "/" + delivery.info.name);
        if (active) {
            mAtm.receiverTimedOut(app);
        } else if (app != null) {
            scheduleNext(app);
            mAtm.maybeExit(app);
        }
        pumpOrdered();
    }

    private void scheduleNext(ActivityTaskManagerService.ProcessRecord app) {
        while (true) {
            ManifestDelivery next = null;
            synchronized (this) {
                if (app.exiting || mTimedOut.contains(app) || mAtm.callerProcess(app.pid) != app) return;
                if (mOrderedActive.containsKey(app)) return;
                for (ManifestDelivery delivery : mManifest) {
                    if (delivery.app == app && delivery.dispatched) return;
                    if (next == null && delivery.app == app) next = delivery;
                }
                if (next == null) return;
                OrderedDelivery waiting = firstOrdered(app);
                if (waiting != null && waiting.sequence < next.sequence) return;
                if (!deliveryCurrent(next)) {
                    removeDelivery(next);
                    continue;
                }
                next.dispatched = true;
                armTimeout(next);
            }
            SystemServer.log("scheduleReceiver " + next.info.packageName + "/" + next.info.name
                    + " in " + app);
            try {
                if (!deliveryCurrent(next)) {
                    synchronized (this) { removeDelivery(next); }
                    continue;
                }
                app.thread.scheduleReceiver(next.intent, next.info,
                        CompatibilityInfo.DEFAULT_COMPATIBILITY_INFO,
                        android.app.Activity.RESULT_OK, null /* data */, null /* extras */,
                        false /* ordered */, false /* assumeDelivered */, 0 /* sendingUser */,
                        ActivityManager.PROCESS_STATE_RECEIVER, next.sendingUid, next.sendingPackage);
                return;
            } catch (RemoteException | RuntimeException failedDelivery) {
                SystemServer.log("scheduleReceiver: " + failedDelivery);
                synchronized (this) { removeDelivery(next); }
                // Drain failed Binder deliveries without recursively growing the server stack.
            }
        }
    }

    private boolean deliveryCurrent(ManifestDelivery delivery) {
        return delivery.sender.lifetime.getAsBoolean()
                && delivery.owner == mPm.get(delivery.info.packageName)
                && !mPm.isRemovalPending(delivery.info.packageName)
                && !mPm.permissions().isReviewRequired(delivery.owner)
                && delivery.owner.componentEnabled(delivery.info.name, ApkPackage.ComponentKind.RECEIVER);
    }

    /** Remove queued work, but retain an in-flight acknowledgement's unique slot. */
    void cleanupDisabledPackageComponents(PackageManagerService.EnabledChange change) {
        Set<ActivityTaskManagerService.ProcessRecord> reconsider = new HashSet<>();
        synchronized (this) {
            for (ManifestDelivery delivery : new ArrayList<>(mManifest)) {
                if (!change.disables(mPm, delivery.owner, delivery.info.name, ApkPackage.ComponentKind.RECEIVER)) continue;
                // ActivityThread acknowledges with its process Binder, not a delivery
                // token. Reusing this slot before its finish would misattribute a late
                // acknowledgement to an unrelated receiver in the same process.
                if (!delivery.dispatched) {
                    if (delivery.app != null) reconsider.add(delivery.app);
                    removeDelivery(delivery);
                }
            }
            for (OrderedBroadcast chain : mOrdered) {
                for (int i = chain.targets.size() - 1; i >= chain.next; i--) {
                    OrderedTarget target = chain.targets.get(i);
                    if (disabledTarget(change, target)) chain.targets.remove(i);
                }
                OrderedDelivery active = chain.active;
                if (active == null || !disabledTarget(change, active.target)) continue;
                if (active.app != null) reconsider.add(active.app);
                if (!active.dispatched) completeOrdered(active);
            }
        }
        pumpOrdered();
        for (ActivityTaskManagerService.ProcessRecord app : reconsider) scheduleNext(app);
    }

    private boolean disabledTarget(PackageManagerService.EnabledChange change, OrderedTarget target) {
        return target.info == null ? target.owner == change.pkg && change.disablesApplication(mPm)
                : change.disables(mPm, target.owner, target.info.name, ApkPackage.ComponentKind.RECEIVER);
    }

    /** The process went away: so did its registered receivers. */
    void processDied(ActivityTaskManagerService.ProcessRecord app) {
        synchronized (this) {
            mRegistered.values().removeIf(rl -> {
                if (rl.app != app) return false;
                StickyBroadcasts.receiverUnregistered(rl);
                return true;
            });
            mTimedOut.remove(app);
            for (ManifestDelivery delivery : new ArrayList<>(mManifest)) {
                // Unassigned work may already target a replacement process that
                // started after ATM removed this old generation but before cleanup.
                if (delivery.app == app) removeDelivery(delivery);
            }
            for (OrderedBroadcast chain : mOrdered) {
                if (chain.active != null && chain.active.app == app) completeOrdered(chain.active);
                if (chain.senderApp == app) chain.expired = true;
            }
        }
        pumpOrdered();
    }
}
