/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.app.ActivityManager;
import android.app.ApplicationThreadConstants;
import android.app.ContentProviderHolder;
import android.app.IActivityManager;
import android.app.IApplicationThread;
import android.app.IServiceConnection;
import android.app.Notification;
import android.content.ComponentName;
import android.content.Context;
import android.content.IIntentReceiver;
import android.content.IIntentSender;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ApplicationInfo;
import android.content.pm.FeatureInfo;
import android.content.pm.PackageManager;
import android.content.pm.ProviderInfo;
import android.content.pm.ProviderInfoList;
import android.content.pm.SystemFeaturesCache;
import android.content.pm.UserInfo;
import android.content.res.CompatibilityInfo;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.RemoteCallback;
import android.os.RemoteException;
import android.os.SystemClock;
import android.system.Os;
import android.util.ArrayMap;

import com.android.internal.os.ApplicationSharedMemory;

import java.io.FileDescriptor;
import java.io.IOException;
import java.util.List;

/**
 * {@code activity}: ActivityManagerService, lite. Answers what an app's lifecycle asks of
 * it, and attaches app processes ({@link #attachApplication}): the process is handed to
 * {@link ActivityTaskManagerService}, which binds it to a package and starts its
 * activities.
 */
public final class ActivityManagerService extends IActivityManager.Default {
    private final ActivityTaskManagerService mAtm;
    private final CallerIdentity mCallers;
    private final PackageManagerService mPm;
    private final PermissionPolicy mPermissions;
    private final ActiveServices mServices;
    private final BroadcastController mBroadcasts;
    private final ContentProviders mProviders;
    private ApplicationSharedMemory mSharedMemory;  // created on the first bind
    private final PendingIntents mPendingIntents;
    private volatile DesktopShortcutService mShortcuts;
    private volatile java.util.function.BooleanSupplier mShortcutAwake = () -> false;
    // Observation history only, guarded by ATM. Never used to answer foreground queries.
    private android.util.SparseIntArray mShortcutObservedStates;
    private final ShortcutProcessState.Evaluation mShortcutEvaluation = new ShortcutProcessState.Evaluation();

    ActivityManagerService(ActivityTaskManagerService atm, PackageManagerService pm,
            NotificationManagerService notifications) {
        mAtm = atm;
        mPm = pm;
        mCallers = new CallerIdentity(pm, atm);
        mPermissions = pm.permissions();
        mPermissions.attach(mCallers);
        mServices = new ActiveServices(atm, pm, notifications);
        mBroadcasts = new BroadcastController(atm, pm);
        mProviders = new ContentProviders(pm, atm);
        mPendingIntents = new PendingIntents(this, pm);
        atm.setActivityManager(this);
        pm.appOps().attach(mCallers, this::appOpsUidStates);
        pm.setEnabledStateListener(this::cleanupDisabledPackageComponents,
                change -> atm.restartForEnabledState(change.pkg, () -> change.restartCurrent(pm)));
    }

    /** Like AMS cleanupDisabledPackageComponentsLocked, independent of process killing. */
    private void cleanupDisabledPackageComponents(PackageManagerService.EnabledChange change) {
        // Each controller rechecks current owner/state, including after local reentry.
        // Never nest the controllers' monitors or call an application under PM's lock.
        mAtm.cleanupDisabledPackageComponents(change);
        mServices.cleanupDisabledPackageComponents(change);
        mProviders.cleanupDisabledPackageComponents(change);
        mBroadcasts.cleanupDisabledPackageComponents(change);
    }

    CallerIdentity callers() { return mCallers; }

    void attachShortcuts(DesktopShortcutService shortcuts) { mShortcuts = shortcuts; }

    void noteShortcutForeground(java.util.Map<ActivityTaskManagerService.ProcessRecord, Integer> states) {
        android.util.SparseIntArray observed = states.isEmpty() ? null : new android.util.SparseIntArray(states.size());
        for (var process : states.keySet()) {
            observed.put(process.uid, Math.min(observed.get(process.uid, ShortcutProcessState.BACKGROUND), states.get(process)));
        }
        DesktopShortcutService shortcuts = mShortcuts;
        if (shortcuts != null) {
            for (ActivityTaskManagerService.ProcessRecord process : states.keySet()) {
                if (mShortcutObservedStates == null || observed.get(process.uid) != mShortcutObservedStates.get(
                        process.uid, ShortcutProcessState.BACKGROUND)) {
                    shortcuts.noteForeground(process.packageCode);
                }
            }
        }
        mShortcutObservedStates = observed;
    }

    void attachShortcutPower(java.util.function.BooleanSupplier awake) { mShortcutAwake = awake; }

    void refreshShortcutForeground() { mAtm.noteShortcutForeground(null, 0); }

    boolean shortcutState(int uid,
            java.util.Map<ActivityTaskManagerService.ProcessRecord, Integer> roots,
            List<ActivityTaskManagerService.ProcessRecord> processes,
            java.util.function.Predicate<ActivityTaskManagerService.ProcessRecord> current) {
        // Both controllers publish immutable snapshots; never take their monitors under ATM.
        ShortcutProcessState.Evaluation work = mShortcutEvaluation.inUse
                ? new ShortcutProcessState.Evaluation() : mShortcutEvaluation;
        try {
            var states = work.evaluate(mPm, roots, processes, current, mShortcutAwake.getAsBoolean(),
                    mServices.shortcutSnapshot(), mProviders.shortcutSnapshot());
            noteShortcutForeground(states);
            for (var process : states.keySet()) if (process.uid == uid) return true;
            return false;
        } finally { work.clear(processes.size()); }
    }

    void flushShortcutQuota() {
        DesktopShortcutService shortcuts = mShortcuts;
        if (shortcuts != null) shortcuts.flushQuota();
    }

    SettingsProvider settingsProvider() { return mProviders.settingsProvider(); }
    private java.util.Map<Integer, AppOpsService.UidState> appOpsUidStates() {
        java.util.Map<Integer, AppOpsService.UidState> states = mAtm.appOpsUidStates();
        mServices.addAppOpsForegroundServices(states);
        return states;
    }

    int cameraForegroundState(int uid) {
        AppOpsService.UidState state = appOpsUidStates().get(uid);
        return state != null && (state.capabilities()
                & ActivityManager.PROCESS_CAPABILITY_FOREGROUND_CAMERA) != 0 ? state.state() : -1;
    }


    void setAccountManager(AccountManagerService accounts) { mAtm.setAccountManager(accounts); }

    void invalidatePermissionCaches() {
        if (!String.valueOf(android.os.Process.SYSTEM_UID).equals(System.getenv("GESHER_BINDER_UID"))) {
            // In-process compatibility services share the app's read-only region;
            // they must not replace ActivityThread's singleton with a system region.
            android.app.PropertyInvalidatedCache.disableForCurrentProcess("getPermissionRequestState");
            return;
        }
        try { sharedMemory(); }
        catch (IOException e) { throw new IllegalStateException("Permission cache shared memory unavailable", e); }
        PackageManager.invalidatePackageInfoCache();
    }

    void stopServicesForPackage(String packageName) { mServices.stopPackage(packageName); }

    /** A task was removed: its package's started services stop or get onTaskRemoved. */
    void cleanUpServicesForRemovedTask(Intent baseIntent) {
        mServices.cleanUpServicesForRemovedTask(baseIntent);
    }

    /** Permission revocation kills the uid without force-stopping its package or its jobs. */
    void killProcessesForExactAlarmRevocation(ApkPackage expected,
            java.util.function.BooleanSupplier stillRevoked) {
        mAtm.killUidForPermissionChange(expected, stillRevoked);
    }

    boolean hasForegroundServiceNotification(String packageName, String channelId) {
        return mServices.hasForegroundServiceNotification(packageName, channelId);
    }

    /** An app process is gone: its services, receivers and providers too. */
    void processDied(ActivityTaskManagerService.ProcessRecord app) {
        mServices.processDied(app);
        mPm.appOps().requestUidStateRefresh();
        mBroadcasts.processDied(app);
        // Providers it used: their processes may have no other client left.
        for (ActivityTaskManagerService.ProcessRecord p : mProviders.processDied(app)) {
            mAtm.maybeExit(p);
        }
        refreshShortcutForeground();
    }

    /** The process is told to exit: its providers are not handed out any more. */
    void processExiting(ActivityTaskManagerService.ProcessRecord app) {
        mProviders.unpublish(app);
    }

    /** How long a bound widget provider's idle process stays after its last work. */
    static final long WIDGET_PROVIDER_LINGER_MS = 15_000;
    private volatile java.util.function.Predicate<String> mBoundWidgetPackages = name -> false;
    private final java.util.concurrent.ScheduledExecutorService mLingerTimer =
            java.util.concurrent.Executors.newSingleThreadScheduledExecutor(task -> {
                Thread t = new Thread(task, "widget-provider-linger");
                t.setDaemon(true);
                return t;
            });

    /** Server-local: which packages provide widgets a host has bound (AppWidgetService). */
    void setBoundWidgetPackages(java.util.function.Predicate<String> bound) {
        mBoundWidgetPackages = java.util.Objects.requireNonNull(bound);
    }

    /**
     * A bound widget provider's process stays {@link #WIDGET_PROVIDER_LINGER_MS} after its
     * last work instead of exiting at once. On Android it stays cached after its broadcast,
     * and AppWidgetManager converts the widget's collections (binding the provider's own
     * RemoteViewsService) on a background thread after onUpdate or onReceive returned.
     * Afterwards it is asked about again, without counting as new work.
     */
    private boolean lingers(ActivityTaskManagerService.ProcessRecord app) {
        // Host fixtures may allocate this service without its field initializers.
        java.util.function.Predicate<String> bound = mBoundWidgetPackages;
        if (app == null || bound == null || mLingerTimer == null || !bound.test(app.packageName)) return false;
        long left = app.lastActive + WIDGET_PROVIDER_LINGER_MS - android.os.SystemClock.uptimeMillis();
        if (left <= 0) return false;
        mLingerTimer.schedule(() -> { if (!app.dead) mAtm.exitIfUnused(app); }, left + 50,
                java.util.concurrent.TimeUnit.MILLISECONDS);
        return true;
    }

    /**
     * Whether something keeps the process although it has no activity: a service of it,
     * a manifest receiver waiting/executing, a provider another package uses, or a bound
     * widget provider's short linger ({@link #lingers}).
     */
    boolean keepsAlive(ActivityTaskManagerService.ProcessRecord app) {
        if (app != null && GmsPackageSupport.PACKAGE_GMS.equals(app.packageName)) return true;
        if (lingers(app)) return true;
        return mServices.hasServices(app) || mBroadcasts.hasReceivers(app) || mProviders.hasClients(app);
    }

    /**
     * Whether the app process keeps the device from its idle shutdown without an activity
     * (ActivityTaskManagerService.idleSince): it runs a foreground service, as a navigation
     * or music app does. GMS's processes never do (they serve the apps).
     */
    boolean keepsDeviceBusy(ActivityTaskManagerService.ProcessRecord app) {
        if (app == null || GmsPackageSupport.PACKAGE_GMS.equals(app.packageName)) return false;
        return mServices.hasForegroundService(app);
    }

    /**
     * Whether the process runs for good, never reaped when idle: microG's main process
     * (its accounts, location, the chimera provider every client asks for) and its
     * {@code :persistent} process (Cloud Messaging's MCS connection, check-in). Its other
     * processes ({@code com.google.android.gms.unstable}: DroidGuard; {@code :ui}) start on
     * demand like any app's.
     */
    boolean isPersistent(ActivityTaskManagerService.ProcessRecord app) {
        return app != null && GmsPackageSupport.PACKAGE_GMS.equals(app.packageName)
                && (GmsPackageSupport.PACKAGE_GMS.equals(app.processName)
                        || (GmsPackageSupport.PACKAGE_GMS + ":persistent").equals(app.processName));
    }

    /** Commit provider retirement only if no acquisition or newer use won the race. */
    boolean retireUnusedProviders(ActivityTaskManagerService.ProcessRecord app, long expectedActive) {
        return mProviders.retireUnused(app, expectedActive);
    }

    /**
     * Freeze service and broadcast admission before ATM/provider retirement. Both
     * controllers already enter ATM; neither calls the other while holding its lock.
     * No application callback runs here. New service clients cannot attach to the
     * exiting process's old published Binder after this commit.
     */
    boolean commitIdleReap(ActivityTaskManagerService.ProcessRecord app, long now, long idleMs) {
        synchronized (mServices) {
            if (mServices.inUse(app)) return false;
            synchronized (mBroadcasts) {
                if (mBroadcasts.hasReceivers(app) || !mAtm.commitIdleReap(app, now, idleMs)) return false;
                mServices.retireCachedServices(app);
                return true;
            }
        }
    }

    /**
     * Whether something uses the process now, for the idle reaper
     * ({@link ActivityTaskManagerService#reapIdleProcesses}): a service in use (started,
     * bound by another process or the system), a broadcast for it, or a provider reference
     * a client holds. Unlike {@link #keepsAlive}, a binding from the process itself and a
     * client that released its providers do not count.
     */
    boolean inUse(ActivityTaskManagerService.ProcessRecord app) {
        return mServices.inUse(app) || mBroadcasts.hasReceivers(app) || mProviders.hasActiveClients(app);
    }

    @Override
    public List<android.app.ActivityManager.RunningAppProcessInfo> getRunningAppProcesses() {
        List<android.app.ActivityManager.RunningAppProcessInfo> result =
                new java.util.ArrayList<>();
        for (ActivityTaskManagerService.ProcessRecord p : mAtm.processes()) {
            if (p.packageName == null) continue;
            android.app.ActivityManager.RunningAppProcessInfo info =
                    new android.app.ActivityManager.RunningAppProcessInfo(p.processName, p.pid,
                            new String[] {p.packageName});
            ApkPackage installed = mPm.get(p.packageName);
            info.uid = installed == null ? -1 : installed.uid();
            info.importance = !p.activities.isEmpty()
                    ? android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
                    : mServices.hasServices(p)
                            ? android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_SERVICE
                            : android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_CACHED;
            result.add(info);
        }
        return result;
    }

    /**
     * ActivityManager.getMemoryInfo: Windows' physical memory, from /proc/meminfo as Gesher
     * serves it (MemTotal, MemAvailable). Default's answer left every field 0: apps sizing
     * caches by totalMem, or bailing out on lowMemory against a threshold of 0, got nothing.
     */
    @Override
    public void getMemoryInfo(android.app.ActivityManager.MemoryInfo outInfo) {
        if (outInfo == null) return;
        long[] memory = readMemInfo(new java.io.File("/proc/meminfo"));
        long total = memory[0];
        long available = memory[1] > 0 ? memory[1] : memory[2];
        // Android's thresholds come from lmkd's levels; on Windows the paging file stands
        // behind physical memory, so "low" is the last sixteenth (at most 512 MiB).
        long threshold = total > 0 ? Math.min(total / 16, 512L * 1024 * 1024) : 0;
        outInfo.totalMem = total;
        outInfo.availMem = available;
        outInfo.threshold = threshold;
        outInfo.lowMemory = total > 0 && available < threshold;
        outInfo.hiddenAppThreshold = threshold;
        outInfo.secondaryServerThreshold = threshold;
        outInfo.visibleAppThreshold = threshold / 2;
        outInfo.foregroundAppThreshold = threshold / 4;
        outInfo.advertisedMem = total;
    }

    /** MemTotal, MemAvailable and MemFree+Cached, in bytes (0 when unknown). */
    static long[] readMemInfo(java.io.File meminfo) {
        long total = 0, available = 0, free = 0, cached = 0;
        try (java.io.BufferedReader in = new java.io.BufferedReader(new java.io.FileReader(meminfo))) {
            String line;
            while ((line = in.readLine()) != null) {
                String[] parts = line.trim().split("\\s+");
                if (parts.length < 2) continue;
                long kb;
                try {
                    kb = Long.parseLong(parts[1]);
                } catch (NumberFormatException e) {
                    continue;
                }
                long bytes = kb * 1024;
                switch (parts[0]) {
                    case "MemTotal:": total = bytes; break;
                    case "MemAvailable:": available = bytes; break;
                    case "MemFree:": free = bytes; break;
                    case "Cached:": cached = bytes; break;
                    default: break;
                }
            }
        } catch (java.io.IOException | RuntimeException e) {
            // Unknown: the zeros Default answered, never a made-up size.
        }
        return new long[] {total, available, free + cached};
    }

    /**
     * ActivityManager.getMyMemoryState: the calling process's importance, as
     * getRunningAppProcesses reports it. Default left importance 0, which no
     * RunningAppProcessInfo constant names (apps compare it with IMPORTANCE_FOREGROUND).
     */
    @Override
    public void getMyMemoryState(android.app.ActivityManager.RunningAppProcessInfo outState) {
        if (outState == null) return;
        int pid = Binder.getCallingPid();
        ActivityTaskManagerService.ProcessRecord p = mAtm.callerProcess(pid);
        outState.pid = pid;
        outState.uid = Binder.getCallingUid();
        outState.lastTrimLevel = 0;
        outState.importanceReasonCode =
                android.app.ActivityManager.RunningAppProcessInfo.REASON_UNKNOWN;
        if (p == null) {
            // The system server itself, or a process not (yet) attached.
            outState.importance =
                    android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND;
            return;
        }
        outState.processName = p.processName;
        outState.importance = !p.activities.isEmpty()
                ? android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
                : mServices.hasServices(p)
                        ? android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_SERVICE
                        : android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_CACHED;
    }

    /**
     * A process loading another package's code (createPackageContext with CODE): Android
     * kills the dependent when that package is updated. Gesher does not track dependents:
     * one keeps the code it already loaded until it restarts.
     */
    @Override
    public void addPackageDependency(String packageName) {
    }

    /** Binder transactions to a frozen process: Gesher never freezes cached apps. */
    @Override
    public void frozenBinderTransactionDetected(int debugPid, int code, int flags, int err) {
    }

    /** No monkey (UI exerciser) runs on Gesher. */
    @Override
    public boolean isUserAMonkey() {
        return false;
    }

    // --- content providers (ContentProviders) -------------------------------------------

    /** Internal chooser metadata resolution. Android's IntentResolver has
     * GET_ANY_PROVIDER_TYPE; this server-owned chooser uses its platform identity
     * for that metadata lookup only. The resolver/provider handle is never given to
     * the creator, whose identity still controls activity and URI-grant admission. */
    android.content.ContentResolver mimeResolver(ApplicationInfo creator,
            ActivityTaskManagerService.ProcessRecord process) {
        return serverResolver(creator, process, false);
    }

    /**
     * The streams of a Windows Share (docs/windows-share.md). Grant metadata alone
     * cannot authorize a provider's per-caller rows: as for APK install content, a
     * server-hosted provider sees the creator's actual identity and attribution.
     * A remote app provider is read only when owned by or explicitly granted to
     * the creator. The chooser also checks the prepared intent's delegation flags.
     */
    WindowsShare.Streams shareStreams(ApplicationInfo creator,
            ActivityTaskManagerService.ProcessRecord process, WindowsShareWork.Control control) {
        ApkPackage caller = mPm.get(creator.packageName);
        if (caller == null || caller.uid() != creator.uid) throw new SecurityException("Unknown share creator");
        return new WindowsShare.Streams() {
            private <T> T read(Uri uri, ContentRead<T> operation) throws java.io.IOException {
                int mode = uriGrants().installRead(caller, uri);
                if (mode == UriGrants.INSTALL_READ_DENIED) throw new SecurityException("Share content is not readable by its creator");
                return readContent(uri, caller, mode == UriGrants.INSTALL_READ_AS_CALLER, operation);
            }
            @Override public java.io.InputStream open(Uri uri) throws java.io.IOException {
                android.content.res.AssetFileDescriptor asset = read(uri, (provider, source) -> {
                    android.os.ICancellationSignal signal = provider.createCancellationSignal();
                    Runnable cancel = () -> { try { if (signal != null) signal.cancel(); }
                        catch (android.os.RemoteException ignored) { } };
                    control.onCancel(cancel);
                    try { return provider.openAssetFile(source, uri, "r", signal); }
                    finally { control.clear(cancel); }
                });
                if (asset == null) throw new java.io.FileNotFoundException("Provider returned no share content");
                try { return asset.createInputStream(); }
                catch (java.io.IOException | RuntimeException failure) { asset.close(); throw failure; }
            }
            @Override public String displayName(Uri uri) {
                try {
                    return read(uri, (provider, source) -> {
                        android.os.ICancellationSignal signal = provider.createCancellationSignal();
                        Runnable cancel = () -> { try { if (signal != null) signal.cancel(); }
                            catch (android.os.RemoteException ignored) { } };
                        control.onCancel(cancel);
                        try (android.database.Cursor cursor = provider.query(source, uri,
                                new String[]{android.provider.OpenableColumns.DISPLAY_NAME}, null, signal)) {
                            return cursor != null && cursor.moveToFirst() && !cursor.isNull(0) ? cursor.getString(0) : null;
                        } finally { control.clear(cancel); }
                    });
                } catch (java.io.IOException | RuntimeException unavailable) { return null; }
            }
            @Override public String type(Uri uri) {
                try { return read(uri, (provider, source) -> provider.getType(source, uri)); }
                catch (java.io.IOException | RuntimeException unavailable) { return null; }
            }
        };
    }

    /** streams: unstable acquisition (file descriptors) is served by stable connections. */
    private android.content.ContentResolver serverResolver(ApplicationInfo creator,
            ActivityTaskManagerService.ProcessRecord process, boolean streams) {
        ApplicationInfo info = mPm.getApplicationInfo("android", 0, 0);
        // The caller process owns only the temporary provider reference, not the
        // lookup authority. Release it before showing or launching any choice.
        ActivityTaskManagerService.ProcessRecord client = process != null
                && creator.packageName.equals(process.packageName) ? process : null;
        android.content.Context context = new android.content.ContextWrapper(null) {
            @Override public String getPackageName() { return info.packageName; }
            @Override public String getOpPackageName() { return info.packageName; }
            @Override public ApplicationInfo getApplicationInfo() { return info; }
            @Override public int getUserId() { return 0; }
            @Override public android.content.AttributionSource getAttributionSource() {
                return new android.content.AttributionSource(info.uid, info.packageName, null);
            }
        };
        return new android.content.ContentResolver(context) {
            private final java.util.IdentityHashMap<android.content.IContentProvider,
                    java.util.ArrayDeque<ContentProviderHolder>> held = new java.util.IdentityHashMap<>();
            @Override protected android.content.IContentProvider acquireProvider(android.content.Context ignored, String authority) {
                if (!mCallers.isSystem()) throw new SecurityException("Chooser MIME lookup requires server identity");
                if (android.content.ContentProvider.getUserIdFromAuthority(authority, 0) != 0) {
                    throw new SecurityException("Only user 0 is available");
                }
                ContentProviderHolder holder = mProviders.getContentProvider(client, info.packageName,
                        android.content.ContentProvider.getAuthorityWithoutUserId(authority), true, true);
                if (holder == null || holder.provider == null) return null;
                synchronized (held) {
                    held.computeIfAbsent(holder.provider, ignoredProvider -> new java.util.ArrayDeque<>()).add(holder);
                }
                return holder.provider;
            }
            @Override public boolean releaseProvider(android.content.IContentProvider provider) {
                ContentProviderHolder holder;
                synchronized (held) {
                    java.util.ArrayDeque<ContentProviderHolder> holders = held.get(provider);
                    if (holders == null || holders.isEmpty()) return false;
                    holder = holders.removeFirst();
                    if (holders.isEmpty()) held.remove(provider);
                }
                if (!holder.noReleaseNeeded && holder.connection != null) mProviders.removeContentProvider(holder.connection, true);
                return true;
            }
            @Override protected android.content.IContentProvider acquireUnstableProvider(android.content.Context context, String authority) {
                if (!streams) throw new UnsupportedOperationException("MIME resolution uses stable provider acquisition");
                return acquireProvider(context, authority);
            }
            @Override public boolean releaseUnstableProvider(android.content.IContentProvider provider) {
                if (!streams) throw new UnsupportedOperationException("MIME resolution uses stable provider acquisition");
                return releaseProvider(provider);
            }
            @Override public void unstableProviderDied(android.content.IContentProvider provider) {
                if (!streams) throw new UnsupportedOperationException("MIME resolution uses stable provider acquisition");
                // A stable connection's death is handled by the provider registry.
            }
        };
    }

    /**
     * The package installer's read of an install request's content URI (PackageInstallerService
     * InstallRequest; UriGrants.installRead decides the mode). {@code asCaller}: a server-hosted
     * provider is called with the caller's own Binder identity (its live process) and
     * attribution, so it applies that caller's permissions, grants and rows, never the
     * server's. Otherwise an app process's provider is called as the server, which
     * installRead allows only for the caller's own provider or a URI granted to it.
     * {@code cancel} receives the provider's cancellation for a stalled request.
     */
    android.content.res.AssetFileDescriptor openInstallContent(android.net.Uri uri, ApkPackage caller,
            boolean asCaller, java.util.function.Consumer<Runnable> cancel) throws java.io.IOException {
        return readContent(uri, caller, asCaller, (provider, source) -> {
            android.os.ICancellationSignal signal = provider.createCancellationSignal();
            if (signal != null) cancel.accept(() -> {
                try { signal.cancel(); } catch (RemoteException | RuntimeException ignored) { }
            });
            android.content.res.AssetFileDescriptor content = provider.openAssetFile(source, uri, "r", signal);
            if (content == null) throw new java.io.FileNotFoundException("Provider returned no install content");
            return content;
        });
    }

    @FunctionalInterface
    private interface ContentRead<T> {
        T read(android.content.IContentProvider provider, android.content.AttributionSource source)
                throws RemoteException, java.io.IOException;
    }

    /** Installer and Windows Share preserve server-hosted providers' per-caller rows and permissions. */
    private <T> T readContent(Uri uri, ApkPackage caller, boolean asCaller, ContentRead<T> operation)
            throws java.io.IOException {
        if (!mCallers.isSystem()) throw new SecurityException("Content read requires server identity");
        String authority = uri.getAuthority();
        if (authority == null || android.content.ContentProvider.getUserIdFromAuthority(authority, 0) != 0) {
            throw new java.io.FileNotFoundException("Only user 0 content is available");
        }
        ContentProviderHolder holder = mProviders.getContentProvider(null, "android",
                android.content.ContentProvider.getAuthorityWithoutUserId(authority), true, true);
        if (holder == null || holder.provider == null) throw new java.io.FileNotFoundException("No content provider");
        try {
            if (asCaller) {
                if (!(holder.provider.asBinder() instanceof android.os.Binder)) {
                    throw new SecurityException("Content provider is not server hosted");
                }
                int pid = mAtm.installReadPid(caller);
                if (pid <= 0 || !caller.packageName.equals(mCallers.packageForPid(pid))) {
                    throw new java.io.FileNotFoundException("The requesting app has no live process");
                }
                long server = Binder.clearCallingIdentity();
                try {
                    Binder.restoreCallingIdentity(((long) caller.uid() << 32) | (pid & 0xffffffffL));
                    return operation.read(holder.provider, new android.content.AttributionSource.Builder(caller.uid())
                            .setPid(pid).setPackageName(caller.packageName).build());
                } finally { Binder.restoreCallingIdentity(server); }
            }
            return operation.read(holder.provider,
                    new android.content.AttributionSource(android.os.Process.SYSTEM_UID, "android", null));
        } catch (RemoteException died) {
            throw new java.io.IOException("Content provider unavailable", died);
        } finally {
            if (!holder.noReleaseNeeded && holder.connection != null) mProviders.removeContentProvider(holder.connection, true);
        }
    }

    @Override
    public ContentProviderHolder getContentProvider(IApplicationThread caller,
            String callingPackage, String name, int userId, boolean stable) {
        if (userId != 0) throw new SecurityException("Only user 0 is available");
        ActivityTaskManagerService.ProcessRecord app = mAtm.callerProcess(Binder.getCallingPid());
        if (!mCallers.isSystem()) {
            mCallers.requirePackage(callingPackage);
            if (app == null || caller == null || !caller.asBinder().equals(app.thread.asBinder())) {
                throw new SecurityException("Provider request requires its own application thread");
            }
        }
        return mProviders.getContentProvider(app, callingPackage, name, stable, true);
    }

    @Override
    public ContentProviderHolder getContentProviderExternal(String name, int userId,
            IBinder token, String tag) {
        if (userId != 0 || !mCallers.isSystem()) {
            throw new SecurityException("External provider access is restricted to the host");
        }
        return mProviders.getContentProvider(null, null, name);
    }

    /**
     * ContentResolver.getType of a content URI whose provider the app could not acquire (Gmail's
     * settings link, content://ui.email.android.com/settings: no provider): the provider's
     * anonymous type, or none. The answer is owed at once; unanswered, getType waits out its
     * timeout (13 s) on the caller's thread.
     */
    @Override
    public void getMimeTypeFilterAsync(Uri uri, int userId, RemoteCallback resultCallback) {
        if (resultCallback == null) return;
        if (userId != 0) { resultCallback.sendResult(Bundle.EMPTY); return; }
        String authority = uri != null ? uri.getAuthority() : null;
        ContentProviderHolder holder = null;
        try {
            boolean system = mCallers.isSystem();
            String actual = system ? null : mCallers.callerPackage();
            if (authority != null) holder = mProviders.getContentProvider(
                    mAtm.callerProcess(Binder.getCallingPid()), actual, authority);
        } catch (SecurityException denied) {
            // This is an asynchronous result API. A denial must still complete the
            // callback, not strand ContentResolver waiting for its timeout.
        }
        if (holder != null && holder.provider != null) {
            try {
                holder.provider.getTypeAnonymousAsync(uri, resultCallback);
                return;
            } catch (RemoteException e) {
                // Its process is gone: no type.
            }
        }
        resultCallback.sendResult(Bundle.EMPTY);
    }

    @Override
    public void publishContentProviders(IApplicationThread caller,
            List<ContentProviderHolder> providers) {
        ActivityTaskManagerService.ProcessRecord app =
                mAtm.callerProcess(Binder.getCallingPid());
        if (app == null || caller == null || !caller.asBinder().equals(app.thread.asBinder())) {
            throw new SecurityException("Provider publication requires its own application thread");
        }
        mProviders.publishContentProviders(app, providers);
    }

    @Override
    public int checkUriPermission(Uri uri, int pid, int uid, int modeFlags, int userId, IBinder callerToken) {
        return mProviders.uriGrants().check(uri, pid, uid, modeFlags, userId);
    }

    @Override
    public int[] checkUriPermissions(List<Uri> uris, int pid, int uid, int modeFlags,
            int userId, IBinder callerToken) {
        if (uris == null || uris.size() > 1024) throw new IllegalArgumentException("Invalid URI list");
        int[] results = new int[uris.size()];
        for (int i = 0; i < results.length; i++) {
            results[i] = checkUriPermission(uris.get(i), pid, uid, modeFlags, userId, callerToken);
        }
        return results;
    }

    @Override
    public int checkContentUriPermissionFull(Uri uri, int pid, int uid, int modeFlags, int userId) {
        return mProviders.uriGrants().checkFull(uri, pid, uid, modeFlags, userId);
    }

    private void requireUriCaller(IApplicationThread caller) {
        if (mCallers.isSystem()) return;
        mCallers.callerPackage();
        ActivityTaskManagerService.ProcessRecord app = mAtm.callerProcess(Binder.getCallingPid());
        if (app == null || caller == null || !caller.asBinder().equals(app.thread.asBinder())) {
            throw new SecurityException("URI grant requires its own application thread");
        }
    }

    UriGrants uriGrants() { return mProviders.uriGrants(); }
    ContentProviders providers() { return mProviders; }

    /** A system-server receiver of implicit broadcasts with {@code action} from any sender. */
    void addSystemReceiver(String action, java.util.function.Consumer<Intent> receiver) {
        mBroadcasts.addSystemReceiver(action, receiver);
    }
    DocumentsStorageProvider documents() { return mProviders.documents(); }

    @Override
    public void grantUriPermission(IApplicationThread caller, String targetPackage,
            Uri uri, int modeFlags, int userId) {
        requireUriCaller(caller);
        mProviders.uriGrants().grant(targetPackage, uri, modeFlags, userId);
    }

    @Override
    public void revokeUriPermission(IApplicationThread caller, String targetPackage,
            Uri uri, int modeFlags, int userId) {
        requireUriCaller(caller);
        mProviders.uriGrants().revoke(targetPackage, uri, modeFlags, userId);
    }

    @Override
    public boolean refContentProvider(IBinder connection, int stable, int unstable) {
        return mProviders.refContentProvider(connection, stable, unstable);
    }

    @Override
    public void removeContentProvider(IBinder connection, boolean stable) {
        mProviders.removeContentProvider(connection, stable);
    }

    @Override
    public void unstableProviderDied(IBinder connection) {
        mProviders.unstableProviderDied(connection);
    }

    // --- PendingIntents (PendingIntents) ---------------------------------------------------

    /** The PendingIntents (stored notifications make theirs again: NotificationStore). */
    PendingIntents pendingIntents() {
        return mPendingIntents;
    }

    @Override
    public IIntentSender getIntentSenderWithFeature(int type, String packageName,
            String featureId, IBinder token, String resultWho, int requestCode, Intent[] intents,
            String[] resolvedTypes, int flags, Bundle options, int userId) {
        if (userId != 0) throw new SecurityException("Only user 0 is available");
        mCallers.requirePackage(packageName);
        return mPendingIntents.get(type, packageName, requestCode, intents, resolvedTypes,
                flags, options);
    }

    @Override
    public IIntentSender getIntentSender(int type, String packageName, IBinder token,
            String resultWho, int requestCode, Intent[] intents, String[] resolvedTypes,
            int flags, Bundle options, int userId) {
        if (userId != 0) throw new SecurityException("Only user 0 is available");
        mCallers.requirePackage(packageName);
        return mPendingIntents.get(type, packageName, requestCode, intents, resolvedTypes,
                flags, options);
    }

    @Override
    public void cancelIntentSender(IIntentSender sender) {
        mPendingIntents.cancel(sender);
    }

    @Override
    public ActivityManager.PendingIntentInfo getInfoForIntentSender(IIntentSender sender) {
        PendingIntents.Record r = mPendingIntents.record(sender);
        if (r == null) return new ActivityManager.PendingIntentInfo(null, -1, false,
                ActivityManager.INTENT_SENDER_UNKNOWN);
        return new ActivityManager.PendingIntentInfo(r.packageName, r.uid,
                (r.flags & android.app.PendingIntent.FLAG_IMMUTABLE) != 0, r.type);
    }

    @Override
    public boolean registerIntentSenderCancelListenerEx(IIntentSender sender,
            com.android.internal.os.IResultReceiver receiver) {
        return mPendingIntents.registerCancelListener(sender, receiver);
    }

    @Override
    public void unregisterIntentSenderCancelListener(IIntentSender sender,
            com.android.internal.os.IResultReceiver receiver) {
        mPendingIntents.unregisterCancelListener(sender, receiver);
    }

    @Override
    public Intent getIntentForIntentSender(IIntentSender sender) {
        PendingIntents.Record r = mPendingIntents.record(sender);
        if (r != null) mPendingIntents.requireCreator(r);
        return r != null ? new Intent(r.last()) : null;
    }

    @Override
    public boolean isIntentSenderTargetedToPackage(IIntentSender sender) {
        // As ActivityManagerService's: no intent names both a package and a component.
        PendingIntents.Record r = mPendingIntents.record(sender);
        if (r == null) return false;
        for (Intent intent : r.intents) {
            if (intent.getPackage() != null && intent.getComponent() != null) return false;
        }
        return true;
    }

    @Override
    public boolean isIntentSenderAnActivity(IIntentSender sender) {
        PendingIntents.Record r = mPendingIntents.record(sender);
        return r != null && r.type == ActivityManager.INTENT_SENDER_ACTIVITY;
    }

    @Override
    public int sendIntentSender(IApplicationThread caller, IIntentSender target,
            IBinder allowlistToken, int code, Intent intent, String resolvedType,
            IIntentReceiver finishedReceiver, String requiredPermission, Bundle options) {
        return mPendingIntents.sendWithOptions(mPendingIntents.record(target), code, intent, resolvedType,
                finishedReceiver, requiredPermission, options);
    }

    int sendBroadcastFor(String packageName, Intent intent, String resolvedType) {
        return sendBroadcastFor(packageName, intent, resolvedType, null);
    }

    int sendBroadcastFor(String packageName, Intent intent, String resolvedType, String requiredPermission) {
        return sendBroadcastFor(packageName, intent, resolvedType, requiredPermission, () -> true);
    }

    int sendBroadcastFor(String packageName, Intent intent, String resolvedType,
            String requiredPermission, java.util.function.BooleanSupplier lifetime) {
        return sendBroadcastFor(packageName, intent, resolvedType, requiredPermission, lifetime, 0, null);
    }

    int sendBroadcastFor(String packageName, Intent intent, String resolvedType,
            String requiredPermission, java.util.function.BooleanSupplier lifetime,
            int code, IIntentReceiver finishedReceiver) {
        if (!lifetime.getAsBoolean()) return ActivityManager.START_CANCELED;
        // This is server-owned dispatch, including calls made while serving an app's
        // Binder transaction (locale changes). Authenticate the external call at its
        // entry point, then dispatch under the server's actual PID and UID.
        long identity = Binder.clearCallingIdentity();
        try {
            if (finishedReceiver != null) {
                return mBroadcasts.broadcastIntentForPendingIntent(intent, resolvedType,
                        packageName, requiredPermission, lifetime, code, finishedReceiver);
            }
            return mBroadcasts.broadcastIntent(intent, resolvedType, packageName,
                android.os.Process.myPid(), requiredPermission == null ? null : new String[]{requiredPermission},
                null, null, lifetime);
        } finally {
            Binder.restoreCallingIdentity(identity);
        }
    }

    int startActivityFor(String packageName, Intent intent, String resolvedType) {
        return startActivityFor(packageName, intent, resolvedType, () -> true);
    }

    int startActivityFor(String packageName, Intent intent, String resolvedType,
            java.util.function.BooleanSupplier lifetime) {
        return startActivityFor(packageName, intent, resolvedType, lifetime, false);
    }

    int startActivityFor(String packageName, Intent intent, String resolvedType,
            java.util.function.BooleanSupplier lifetime, boolean shareIdentity) {
        if (!lifetime.getAsBoolean()) return ActivityManager.START_CANCELED;
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        return mAtm.startActivityForVerifiedCreator(packageName, intent, resolvedType, lifetime, shareIdentity);
    }

    int startActivitiesFor(String packageName, Intent[] intents, String[] resolvedTypes,
            java.util.function.BooleanSupplier lifetime, boolean shareIdentity, Bundle options) {
        if (!lifetime.getAsBoolean()) return ActivityManager.START_CANCELED;
        intents[0].addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        android.app.ActivityOptions launch = options == null ? android.app.ActivityOptions.makeBasic()
                : android.app.ActivityOptions.fromBundle(options);
        return mAtm.startActivitiesForVerifiedCreator(packageName, intents, resolvedTypes, lifetime,
                launch.setShareIdentityEnabled(shareIdentity).toBundle());
    }

    void startServiceFor(String packageName, Intent intent, String resolvedType,
            boolean foreground) {
        startServiceFor(packageName, intent, resolvedType, foreground, () -> true);
    }

    void startServiceFor(String packageName, Intent intent, String resolvedType,
            boolean foreground, java.util.function.BooleanSupplier lifetime) {
        if (!lifetime.getAsBoolean()) return;
        mServices.startService(null, intent, resolvedType, foreground, packageName, lifetime);
    }

    // --- services (ActiveServices) -------------------------------------------------------

    @Override
    public ComponentName startService(IApplicationThread caller, Intent service,
            String resolvedType, boolean requireForeground, String callingPackage,
            String callingFeatureId, int userId) {
        return mServices.startService(caller, service, resolvedType, requireForeground,
                callingPackage);
    }

    @Override
    public int stopService(IApplicationThread caller, Intent service, String resolvedType,
            int userId) {
        return mServices.stopService(caller, service, resolvedType);
    }

    @Override
    public boolean stopServiceToken(ComponentName className, IBinder token, int startId) {
        return mServices.stopServiceToken(className, token, startId);
    }

    @Override
    public int bindService(IApplicationThread caller, IBinder token, Intent service,
            String resolvedType, IServiceConnection connection, long flags,
            String callingPackage, int userId) {
        return mServices.bindService(caller, service, resolvedType, connection, flags,
                callingPackage);
    }

    int bindSystemService(Intent service, IServiceConnection connection,
            java.util.function.BooleanSupplier lifetime) {
        if (!mCallers.isSystem()) throw new SecurityException("System binding requires host authority");
        return mServices.bindService(null, service, null, connection,
                android.content.Context.BIND_AUTO_CREATE, "android", lifetime);
    }

    @Override
    public int bindServiceInstance(IApplicationThread caller, IBinder token, Intent service,
            String resolvedType, IServiceConnection connection, long flags,
            String instanceName, String callingPackage, int userId) {
        return mServices.bindService(caller, service, resolvedType, connection, flags,
                callingPackage);
    }

    /** The text-services server may bind only the provider generation it selected. */
    int bindSpellChecker(Intent service, IServiceConnection connection,
            java.util.function.BooleanSupplier current) {
        return mServices.bindService(null, service, null, connection,
                Context.BIND_AUTO_CREATE | Context.BIND_IMPORTANT_BACKGROUND, "android", current);
    }

    @Override
    public void publishService(IBinder token, IBinder bindToken, IBinder service) {
        mServices.publishService(token, bindToken, service);
    }

    @Override
    public boolean unbindService(IServiceConnection connection) {
        return mServices.unbindService(connection);
    }

    @Override
    public void unbindFinished(IBinder token, IBinder bindToken) {
        mServices.unbindFinished(token, bindToken);
    }

    @Override
    public void serviceDoneExecuting(IBinder token, int type, int startId, int res) {
        mServices.serviceDoneExecuting(token, type, startId, res);
    }

    @Override
    public void setServiceForeground(ComponentName className, IBinder token, int id,
            Notification notification, int flags, int foregroundServiceType) {
        mServices.setServiceForeground(className, token, id, notification, flags,
                foregroundServiceType);
    }

    @Override
    public int getForegroundServiceType(ComponentName className, IBinder token) {
        return mServices.getForegroundServiceType(className, token);
    }

    @Override
    public IBinder peekService(Intent service, String resolvedType, String callingPackage) {
        return mServices.peekService(service, resolvedType);
    }

    @Override
    public void updateServiceGroup(IServiceConnection connection, int group, int importance) {
        // No process groups to put the service's process in.
    }

    // --- broadcasts (BroadcastController) ------------------------------------------------

    /** Internal account event with authority pinned to the recipient's install lifetime. */
    void broadcastAccountChange(Intent intent, java.util.function.BooleanSupplier lifetime) {
        if (!mCallers.isSystem()) throw new SecurityException("Account broadcasts require the system");
        mBroadcasts.broadcastIntent(intent, null, null, Binder.getCallingPid(),
                null, null, null, lifetime);
    }

    @Override
    public Intent registerReceiverWithFeature(IApplicationThread caller, String callerPackage,
            String callingFeatureId, String receiverId, IIntentReceiver receiver,
            IntentFilter filter, String requiredPermission, int userId, int flags) {
        return mBroadcasts.registerReceiver(caller, callerPackage, receiver, filter,
                Binder.getCallingPid(), requiredPermission, flags);
    }

    @Override
    public Intent registerReceiver(IApplicationThread caller, String callerPackage,
            IIntentReceiver receiver, IntentFilter filter, String requiredPermission,
            int userId, int flags) {
        return mBroadcasts.registerReceiver(caller, callerPackage, receiver, filter,
                Binder.getCallingPid(), requiredPermission, flags);
    }

    @Override
    public void unregisterReceiver(IIntentReceiver receiver) {
        mBroadcasts.unregisterReceiver(receiver);
    }

    @Override
    public void forceStopPackage(String packageName, int userId) {
        if (userId != 0) throw new IllegalArgumentException("only user 0 is available");
        mCallers.requireSystemOrPackage(packageName);
        mAtm.forceStopPackage(packageName);
    }

    @Override
    public int broadcastIntentWithFeature(IApplicationThread caller, String callingFeatureId,
            Intent intent, String resolvedType, IIntentReceiver resultTo, int resultCode,
            String resultData, Bundle map, String[] requiredPermissions,
            String[] excludePermissions, String[] excludePackages, int appOp, Bundle options,
            boolean serialized, boolean sticky, int userId) {
        if (userId != 0) throw new SecurityException("Only the current Gesher user is supported");
        if ((serialized || resultTo != null) && (sticky || appOp != android.app.AppOpsManager.OP_NONE)) {
            throw new UnsupportedOperationException("Sticky or app-op acknowledged broadcasts are unsupported");
        }
        ActivityTaskManagerService.ProcessRecord app =
                mAtm.callerProcess(Binder.getCallingPid());
        return mBroadcasts.broadcastIntent(caller, intent, resolvedType,
                app != null ? app.packageName : null, Binder.getCallingPid(),
                resultTo, resultCode, resultData, map,
                requiredPermissions, excludePermissions, excludePackages, serialized);
    }

    @Override
    public int broadcastIntent(IApplicationThread caller, Intent intent, String resolvedType,
            IIntentReceiver resultTo, int resultCode, String resultData, Bundle map,
            String[] requiredPermissions, int appOp, Bundle options, boolean serialized,
            boolean sticky, int userId) {
        return broadcastIntentWithFeature(caller, null, intent, resolvedType, resultTo,
                resultCode, resultData, map, requiredPermissions, null, null, appOp, options,
                serialized, sticky, userId);
    }

    @Override
    public void finishReceiver(IBinder who, int resultCode, String resultData, Bundle map,
            boolean abortBroadcast, int flags) {
        mBroadcasts.finishReceiver(who, resultCode, resultData, map, abortBroadcast, flags);
    }

    @Override
    public int checkPermission(String permission, int pid, int uid) {
        return mPermissions.checkProcessPermission(permission, pid, uid);
    }

    @Override
    public int checkPermissionForDevice(String permission, int pid, int uid, int deviceId) {
        return mPermissions.checkProcessPermission(permission, pid, uid);
    }

    @Override
    public UserInfo getCurrentUser() {
        return Services.UserManager.owner();
    }

    @Override
    public boolean handleApplicationWtf(android.os.IBinder app, String tag, boolean system,
            android.app.ApplicationErrorReport.ParcelableCrashInfo crashInfo,
            int immediateCallerPid) {
        SystemServer.log("wtf from pid " + Binder.getCallingPid() + ": " + tag + ": "
                + (crashInfo != null ? crashInfo.exceptionMessage : ""));
        return false;  // the process is not killed
    }

    @Override
    public void setRenderThread(int tid) {
        // No scheduling policies to apply.
    }

    @Override
    public void reportOptimizationInfo(android.os.IBinder app, String compilerFilter,
            String compilationReason) {
        // Nothing records dexopt state.
    }

    @Override
    public void attachApplication(IApplicationThread app, long startSeq) {
        mAtm.attachApplication(app, Binder.getCallingPid(), startSeq);
    }

    @Override
    public void finishAttachApplication(long startSeq, long timestampApplicationOnCreateNs) {
        mAtm.finishAttachApplication(Binder.getCallingPid());
    }

    /**
     * IApplicationThread.bindApplication, with what ActivityManagerService's
     * attachApplicationLocked sends: the configuration, the package's content providers
     * (installed by the process before Application.onCreate), no instrumentation,
     * no services map (the app asks servicemanager), no font map (Typeface loads the
     * preinstalled one) and the shared memory region with the system features.
     */
    void bindApplication(ActivityTaskManagerService.ProcessRecord app, ApplicationInfo ai,
            android.content.res.Configuration config) throws Exception {
        IApplicationThread thread = app.thread;
        FileDescriptor sharedMemory = sharedMemory().getReadOnlyFileDescriptor();
        Bundle coreSettings = new Bundle();
        // CoreSettingsObserver's bundle: the default device's settings, by device id.
        coreSettings.putBundle("0", new Bundle());
        thread.bindApplication(ai.processName != null ? ai.processName : ai.packageName, ai,
                null /* sdkSandboxClientAppVolumeUuid */, null /* sdkSandboxClientAppPackage */,
                false /* isSdkInSandbox */,
                ProviderInfoList.fromList(mProviders.providersFor(app, ai)),
                null /* instrumentationName */, null /* profilerInfo */,
                null /* instrumentationArgs */, null /* instrumentationWatcher */,
                null /* instrumentationUiConnection */, ApplicationThreadConstants.DEBUG_OFF,
                false /* enableBinderTracking */, false /* trackAllocation */,
                false /* isRestrictedBackupMode */, false /* persistent */,
                config /* the package's: LocaleManagerService */,
                CompatibilityInfo.DEFAULT_COMPATIBILITY_INFO,
                null /* services */, coreSettings, "unknown" /* buildSerial */,
                null /* autofillOptions */, null /* contentCaptureOptions */,
                CompatChanges.disabledFor(ai.targetSdkVersion), new long[0] /* loggableCompatChanges */,
                false /* logChangeChecksToStatsD */, null /* serializedSystemFontMap */,
                sharedMemory, SystemClock.elapsedRealtime(), SystemClock.uptimeMillis());
        if (!(thread.asBinder() instanceof Binder)) {
            Os.close(sharedMemory);  // the Parcel sent a duplicate
        }
    }

    /**
     * The ApplicationSharedMemory every app maps read-only, as SystemServer creates it:
     * here with no system features (the headless device declares none).
     */
    private synchronized ApplicationSharedMemory sharedMemory() throws IOException {
        boolean system = String.valueOf(android.os.Process.SYSTEM_UID)
                .equals(System.getenv("GESHER_BINDER_UID"));
        if (mSharedMemory == null && system && ApplicationSharedMemory.sInstance != null) {
            mSharedMemory = ApplicationSharedMemory.sInstance;
        }
        if (mSharedMemory == null) {
            ApplicationSharedMemory m = ApplicationSharedMemory.create();
            // SystemServer writes PackageManagerService's features: the device's
            // (PackageManagerService.FEATURES).
            m.writeSystemFeaturesCache(new SystemFeaturesCache(
                    new ArrayMap<String, FeatureInfo>(PackageManagerService.FEATURES))
                    .getSdkFeatureVersions());
            // WindowManagerService keeps the animator duration scale there: 1.
            m.setCurrentAnimatorScale(1f);
            if (system) ApplicationSharedMemory.setInstance(m);
            mSharedMemory = m;
        }
        return mSharedMemory;
    }
}
