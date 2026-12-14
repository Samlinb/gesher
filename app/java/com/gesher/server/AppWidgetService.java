/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.Manifest;
import android.app.ActivityManager;
import android.app.IApplicationThread;
import android.app.IServiceConnection;
import android.appwidget.AppWidgetEvent;
import android.appwidget.AppWidgetManager;
import android.appwidget.AppWidgetProviderInfo;
import android.appwidget.PendingHostUpdate;
import android.content.ComponentName;
import android.content.ContentResolver;
import android.content.Intent;
import android.content.IntentSender;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.IPinItemRequest;
import android.content.pm.LauncherApps;
import android.content.pm.PackageManager;
import android.content.pm.ParceledListSlice;
import android.content.pm.ResolveInfo;
import android.content.pm.ShortcutInfo;
import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.content.res.TypedArray;
import android.content.res.XmlResourceParser;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Process;
import android.os.RemoteException;
import android.os.SystemClock;
import android.util.AtomicFile;
import android.util.DisplayMetrics;
import android.util.SizeF;
import android.util.TypedValue;
import android.util.Xml;
import android.view.View;
import android.widget.RemoteViews;

import com.android.internal.appwidget.IAppWidgetHost;
import com.android.modules.utils.TypedXmlPullParser;
import com.android.modules.utils.TypedXmlSerializer;

import org.xmlpull.v1.XmlPullParser;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.TreeMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;

/**
 * {@code appwidget}: App Widgets (docs/app-widgets.md, ADR 0098), Gesher's counterpart of
 * frameworks/base AppWidgetServiceImpl for the device's one user. Providers are the
 * installed receivers that handle {@link AppWidgetManager#ACTION_APPWIDGET_UPDATE} and
 * carry {@link AppWidgetManager#META_DATA_APPWIDGET_PROVIDER} metadata, parsed from the
 * provider's own resources. Hosts (Gesher Widgets, or any installed app that uses
 * AppWidgetHost) allocate widget ids, bind them to providers with the bind permission or
 * the user's consent, and receive the providers' RemoteViews; providers receive the
 * ENABLED, UPDATE, OPTIONS_CHANGED, DELETED and DISABLED broadcasts and their
 * updatePeriodMillis updates while the device runs. Widgets, hosts and bind grants are
 * kept in {@code <data>/system/appwidgets.xml} across device restarts; RemoteViews are
 * not (providers get an UPDATE when the device starts, as on a phone's boot).
 *
 * <p>Collections: framework.jar's {@code remoteAdapterConversion} flag is on, so a
 * provider's {@code setRemoteAdapter(int, Intent)} is converted into RemoteCollectionItems
 * in the provider's own process, and {@link #bindRemoteViewsService} is unsupported, as in
 * AOSP with that flag.
 *
 * <p>Not implemented, as on a device without them: work profiles and cross-profile
 * providers, backup and restore (APPWIDGET_RESTORED, HOST_RESTORED), keyguard widgets,
 * stopped/suspended-package masking.
 */
final class AppWidgetService extends com.android.internal.appwidget.IAppWidgetService.Default {
    /** Gesher Widgets, the device's widget host and the bind/pin confirmation screens. */
    static final String HOST_PACKAGE = "com.gesher.widgets";
    static final String CONFIRM_PIN_ACTIVITY = HOST_PACKAGE + ".ConfirmPinActivity";
    /**
     * The bind option Gesher Widgets' consent screen sets to the app that asked
     * (ACTION_APPWIDGET_BIND): it may bind only that app's own, unbound widget. Not kept.
     */
    static final String EXTRA_BIND_FOR = "com.gesher.widgets.extra.BIND_FOR";
    /** AOSP's MIN_UPDATE_PERIOD for a user build. */
    static final long MIN_UPDATE_PERIOD_MS = 30 * 60 * 1000L;
    static final int MAX_HOSTS_PER_PACKAGE = 20;
    static final int MAX_WIDGETS_PER_HOST = 200;
    /** Generated previews: AOSP's default rate limit, two calls an hour per provider. */
    static final long PREVIEW_INTERVAL_MS = 60 * 60 * 1000L;
    static final int PREVIEW_CALLS_PER_INTERVAL = 2;
    private static final int MAX_EVENTS = 512;
    private static final int ID_VIEWS_UPDATE = 0;
    private static final int ID_PROVIDER_CHANGED = 1;

    /**
     * What the service needs from the rest of the system server. {@link Server} is the
     * production one; isolated tests supply their own identity and record the effects.
     */
    interface Environment {
        /** The authenticated caller's installed code; null for the system server or shell. */
        ApkPackage caller();
        /** Whether the caller holds {@code permission} (granted, as checkUidPermission). */
        boolean callerHolds(String permission);
        /** Whether {@code uid} has a foreground activity or foreground service. */
        boolean foreground(int uid);
        /** Whether {@code source} may see {@code target} (package visibility). */
        boolean canSee(String source, String target);
        /** Whether {@code uid} may read the content {@code uri} (its provider or a grant). */
        boolean canRead(Uri uri, int uid);
        /** An explicit broadcast sent by the system. */
        void broadcast(Intent intent);
        /** Starts an activity as the system; returns an ActivityManager.START_* code. */
        int startActivity(Intent intent);
        /** A one-shot, immutable activity IntentSender created by the system. */
        IntentSender activitySender(Intent intent);
        /** Sends an app's IntentSender with {@code fillIn}, as the system. */
        void send(IntentSender sender, Intent fillIn);
        /** Runs {@code task} every {@code periodMs}, first after {@code periodMs}. */
        Runnable repeat(Runnable task, long periodMs);
    }

    private final PackageManagerService mPm;
    private final Environment mEnv;
    private final AtomicFile mFile;
    private final Object mLock = new Object();
    /** Host callbacks, broadcasts and saves, in order, outside {@link #mLock}. */
    private final java.util.concurrent.ThreadPoolExecutor mDispatch =
            new java.util.concurrent.ThreadPoolExecutor(1, 1, 0, TimeUnit.MILLISECONDS,
                    new java.util.concurrent.LinkedBlockingQueue<>(), task -> {
                        Thread t = new Thread(task, "appwidget");
                        t.setDaemon(true);
                        return t;
                    });

    private final Map<ComponentName, Provider> mProviders = new LinkedHashMap<>();
    private final List<Host> mHosts = new ArrayList<>();
    private final List<Widget> mWidgets = new ArrayList<>();
    /** Packages the user allowed to bind widgets without asking (AOSP's allowlist). */
    private final Map<String, GrantState> mBindGrants = new LinkedHashMap<>();
    private final Map<Integer, Long> mConfigurePending = new HashMap<>();
    private final Set<ComponentName> mExtendsProvider = new HashSet<>();
    private final ArrayDeque<ReportedEvent> mEvents = new ArrayDeque<>();
    private int mNextId;
    private long mSequence;
    private boolean mLoaded;
    private boolean mSaveQueued;
    private ApkPackage mTrustedHost;

    AppWidgetService(PackageManagerService pm, Environment env, File stateFile) {
        mPm = pm;
        mEnv = env;
        mFile = stateFile == null ? null : new AtomicFile(stateFile);
    }

    /** The production environment, over the activity manager's services. */
    static Environment serverEnvironment(ActivityManagerService am, ActivityTaskManagerService atm,
            PackageManagerService pm) {
        return new Server(am, atm, pm);
    }

    // --- state ----------------------------------------------------------------------------

    static final class Provider {
        final ComponentName component;
        int uid;
        ApkPackage owner;
        ActivityInfo receiver;
        AppWidgetProviderInfo info;
        /** The metadata key updateAppWidgetProviderInfo selected; null for the manifest's. */
        String infoTag;
        final List<Widget> widgets = new ArrayList<>();
        Runnable periodic;
        long periodMs;
        final Map<Integer, RemoteViews> previews = new TreeMap<>();
        final ArrayDeque<Long> previewCalls = new ArrayDeque<>();

        Provider(ComponentName component) { this.component = component; }

        String packageName() { return component.getPackageName(); }
    }

    static final class Host {
        final int uid;
        final String packageName;
        final int hostId;
        final String owner;
        IAppWidgetHost callbacks;
        /** The death recipient linked to {@link #callbacks}' binder; one at a time. */
        IBinder.DeathRecipient death;
        final List<Widget> widgets = new ArrayList<>();
        long lastSequence;

        Host(int uid, String packageName, int hostId, String owner) {
            this.uid = uid;
            this.packageName = packageName;
            this.hostId = hostId;
            this.owner = owner;
        }

        boolean is(int uid, String packageName, int hostId) {
            return this.uid == uid && this.hostId == hostId && this.packageName.equals(packageName);
        }
    }

    static final class Widget {
        final int id;
        Host host;
        Provider provider;
        RemoteViews views;
        Bundle options = new Bundle();
        boolean configPending;
        /** The latest update of each kind (ID_VIEWS_UPDATE, ID_PROVIDER_CHANGED, view ids). */
        final Map<Integer, Long> sequences = new LinkedHashMap<>();

        Widget(int id) { this.id = id; }
    }

    private record ReportedEvent(String providerPackage, AppWidgetEvent event) { }

    // --- the device ------------------------------------------------------------------------

    /**
     * The device started: providers that have widgets get ENABLED and UPDATE and their
     * periodic updates, as AppWidgetServiceImpl.handleUserUnlocked does at boot.
     */
    void systemReady() {
        synchronized (mLock) {
            ensureLoadedLocked();
            for (Provider provider : mProviders.values()) {
                if (provider.widgets.isEmpty()) continue;
                int[] ids = ids(provider.widgets);
                sendLocked(intent(AppWidgetManager.ACTION_APPWIDGET_ENABLED, provider));
                sendLocked(updateIntent(provider, ids));
                schedulePeriodicLocked(provider);
            }
        }
    }

    /**
     * The built-in host (app/gesher-widgets) the device just installed from the runtime:
     * this installation, and only while it stays the installed one, acts as the device's
     * launcher does on Android (BIND_APPWIDGET, MODIFY_APPWIDGET_BIND_PERMISSIONS, the pin
     * confirmation). Another APK under the same name never inherits it.
     */
    void trustBuiltInHost(ApkPackage installed) {
        synchronized (mLock) {
            mTrustedHost = installed;
        }
    }

    private boolean trustedHostLocked(ApkPackage code) {
        return code != null && code == mTrustedHost && mPm.get(HOST_PACKAGE) == code
                && !mPm.isRemovalPending(HOST_PACKAGE);
    }

    /** A package was installed, updated or had components enabled or disabled. */
    void packageChanged(String packageName) {
        synchronized (mLock) {
            if (!mLoaded) return;
            boolean changed = false;
            for (Host host : new ArrayList<>(mHosts)) {
                if (host.packageName.equals(packageName) && !currentHost(host)) {
                    deleteHostLocked(host);
                    changed = true;
                }
            }
            if (refreshProvidersLocked(packageName) || changed) {
                notifyProvidersChangedLocked();
                saveLocked();
            }
        }
    }

    /** A package was removed for good: its providers, widgets and hosts go with it. */
    void packageRemoved(String packageName) {
        synchronized (mLock) {
            if (!mLoaded) return;
            boolean changed = false;
            for (Provider provider : new ArrayList<>(mProviders.values())) {
                if (provider.packageName().equals(packageName)) {
                    deleteProviderLocked(provider);
                    changed = true;
                }
            }
            for (Host host : new ArrayList<>(mHosts)) {
                if (host.packageName.equals(packageName)) {
                    deleteHostLocked(host);
                    changed = true;
                }
            }
            changed |= mBindGrants.remove(packageName) != null;
            if (changed) {
                notifyProvidersChangedLocked();
                saveLocked();
            }
        }
    }

    /**
     * An activity ended. A provider's configuration activity started through
     * {@link #createAppWidgetConfigIntentSender} completes its widget's first configuration
     * when it ends, as AOSP's AppWidgetConfigActivityProxy reports it.
     */
    void activityEnded(ComponentName component, Intent intent) {
        if (component == null || intent == null
                || !AppWidgetManager.ACTION_APPWIDGET_CONFIGURE.equals(intent.getAction())) return;
        int id = intent.getIntExtra(AppWidgetManager.EXTRA_APPWIDGET_ID,
                AppWidgetManager.INVALID_APPWIDGET_ID);
        // The activity manager may report this under its own lock: answer on the dispatch
        // thread, never taking this service's lock inside the activity manager's.
        mDispatch.execute(() -> {
            synchronized (mLock) {
                Widget widget = widgetLocked(id);
                if (widget == null || widget.provider == null || widget.provider.info == null
                        || !component.equals(widget.provider.info.configure)) return;
                if (mConfigurePending.remove(id) == null) return;
                completeConfigurationLocked(widget);
            }
        });
    }

    /** Waits until every queued host callback, broadcast and save has run (tests). */
    void flush() {
        // Dispatched work may queue more (an ended configuration sends its UPDATE): wait
        // until a pass finds nothing queued behind it.
        try {
            for (int pass = 0; pass < 100; pass++) {
                mDispatch.submit(() -> { }).get(30, TimeUnit.SECONDS);
                // The worker may still be finishing the marker, or already be running a
                // task queued behind it: idle means nothing queued and nothing running.
                long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(30);
                while (mDispatch.getQueue().isEmpty() && mDispatch.getActiveCount() > 0
                        && System.nanoTime() < deadline) {
                    Thread.sleep(1);
                }
                if (mDispatch.getQueue().isEmpty() && mDispatch.getActiveCount() == 0) return;
            }
        } catch (Exception e) {
            throw new IllegalStateException("appwidget dispatch did not finish", e);
        }
        throw new IllegalStateException("appwidget dispatch keeps queuing work");
    }

    // --- identity ----------------------------------------------------------------------------

    private ApkPackage caller() {
        return mEnv.caller();
    }

    private static int uidOf(ApkPackage caller) {
        return caller == null ? Process.SYSTEM_UID : caller.uid();
    }

    /** AppOpsManager.checkPackage: {@code packageName} runs under the caller's uid. */
    private void requirePackage(ApkPackage caller, String packageName) {
        if (packageName == null) throw new SecurityException("No calling package");
        if (caller == null) return;
        if (caller.packageName.equals(packageName)) return;
        ApkPackage claimed = mPm.get(packageName);
        if (claimed == null || claimed.uid() != caller.uid()) {
            throw new SecurityException("Package " + packageName + " does not belong to "
                    + caller.uid());
        }
    }

    private boolean bindsWidgetsLocked(ApkPackage caller, String packageName) {
        return caller == null || trustedHostLocked(caller)
                || mEnv.callerHolds(Manifest.permission.BIND_APPWIDGET)
                || hasBindGrantLocked(packageName);
    }

    private boolean hasBindGrantLocked(String packageName) {
        GrantState grant = mBindGrants.get(packageName);
        ApkPackage installed = mPm.get(packageName);
        return grant != null && installed != null && installed.uid() == grant.uid
                && grant.owner.equals(installed.enabledStateOwner()) && !mPm.isRemovalPending(packageName);
    }

    private boolean currentHost(Host host) {
        ApkPackage installed = mPm.get(host.packageName);
        return installed != null && (installed.uid() == host.uid || host.uid == Process.SYSTEM_UID)
                && host.owner.equals(installed.enabledStateOwner())
                && !mPm.isRemovalPending(host.packageName);
    }

    private boolean currentProvider(Provider provider) {
        ApkPackage installed = mPm.get(provider.packageName());
        return installed != null && provider.owner != null && provider.uid == installed.uid()
                && java.util.Objects.equals(provider.owner.enabledStateOwner(), installed.enabledStateOwner())
                && !mPm.isRemovalPending(provider.packageName());
    }

    private boolean holdsBindPermissionLocked(ApkPackage caller) {
        return caller == null || trustedHostLocked(caller)
                || mEnv.callerHolds(Manifest.permission.BIND_APPWIDGET);
    }

    private void requireModifyBindPermissions(ApkPackage caller) {
        synchronized (mLock) {
            if (caller == null || trustedHostLocked(caller)
                    || mEnv.callerHolds(Manifest.permission.MODIFY_APPWIDGET_BIND_PERMISSIONS)) {
                return;
            }
        }
        throw new SecurityException("Requires " + Manifest.permission.MODIFY_APPWIDGET_BIND_PERMISSIONS);
    }

    /** SecurityPolicy.canAccessAppWidget: the host, the provider, or a binder of widgets. */
    private boolean canAccessLocked(Widget widget, ApkPackage caller, String packageName) {
        if (caller != null && (widget.host != null && !currentHost(widget.host)
                || widget.provider != null && !currentProvider(widget.provider))) return false;
        int uid = uidOf(caller);
        // A bound widget belongs to its host and its provider only, even for a binder of
        // widgets (AOSP's first rule); the system server itself is not limited.
        if (caller != null && widget.provider != null
                && !packageName.equals(widget.provider.packageName())
                && widget.host != null && !packageName.equals(widget.host.packageName)) {
            return false;
        }
        if (widget.host != null && widget.host.uid == uid && widget.host.packageName.equals(packageName)) {
            return true;
        }
        if (widget.provider != null && widget.provider.uid == uid
                && widget.provider.packageName().equals(packageName)) {
            return true;
        }
        return holdsBindPermissionLocked(caller);
    }

    private Widget lookupLocked(int id, ApkPackage caller, String packageName) {
        Widget widget = widgetLocked(id);
        return widget != null && canAccessLocked(widget, caller, packageName) ? widget : null;
    }

    private Widget widgetLocked(int id) {
        for (Widget widget : mWidgets) if (widget.id == id) return widget;
        return null;
    }

    private Host hostLocked(int uid, String packageName, int hostId) {
        for (Host host : mHosts) if (host.is(uid, packageName, hostId) && currentHost(host)) return host;
        return null;
    }

    private Host lookupOrAddHostLocked(int uid, String packageName, int hostId) {
        for (Host stale : new ArrayList<>(mHosts)) {
            if (stale.packageName.equals(packageName) && !currentHost(stale)) deleteHostLocked(stale);
        }
        Host host = hostLocked(uid, packageName, hostId);
        if (host != null) return host;
        int count = 0;
        Host oldest = null;
        for (Host h : mHosts) {
            if (h.packageName.equals(packageName) && h.uid == uid) {
                count++;
                if (oldest == null) oldest = h;
            }
        }
        // AOSP ensureHostCountBeforeAddLocked: the oldest host of a package goes first.
        if (count >= MAX_HOSTS_PER_PACKAGE && oldest != null) deleteHostLocked(oldest);
        ApkPackage installed = mPm.get(packageName);
        if (installed == null) throw new IllegalArgumentException("Unknown widget host package");
        host = new Host(uid, packageName, hostId, installed.enabledStateOwner());
        mHosts.add(host);
        return host;
    }

    // --- IAppWidgetService: hosts -------------------------------------------------------------

    @Override
    public ParceledListSlice<PendingHostUpdate> startListening(IAppWidgetHost callbacks,
            String callingPackage, int hostId, int[] appWidgetIds) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        Objects.requireNonNull(callbacks, "callbacks");
        synchronized (mLock) {
            ensureLoadedLocked();
            Host host = lookupOrAddHostLocked(uidOf(caller), callingPackage, hostId);
            // The callbacks this replaces stop being watched: one recipient per host.
            clearCallbacksLocked(host);
            IBinder.DeathRecipient death = () -> {
                synchronized (mLock) {
                    if (host.callbacks == callbacks) {
                        host.callbacks = null;
                        host.death = null;
                        pruneHostLocked(host);
                    }
                }
            };
            try {
                // A host process that dies stops listening; its widgets stay.
                callbacks.asBinder().linkToDeath(death, 0);
            } catch (RemoteException dead) {
                return ParceledListSlice.emptyList();
            }
            host.callbacks = callbacks;
            host.death = death;
            long sequence = ++mSequence;
            List<PendingHostUpdate> updates = new ArrayList<>();
            for (int id : appWidgetIds == null ? new int[0] : appWidgetIds) {
                pendingUpdatesLocked(host, id, updates);
            }
            host.lastSequence = sequence;
            return new ParceledListSlice<>(updates);
        }
    }

    /** Host.getPendingUpdatesForIdLocked: what changed since the host last heard. */
    private void pendingUpdatesLocked(Host host, int id, List<PendingHostUpdate> out) {
        for (Widget widget : host.widgets) {
            if (widget.id != id) continue;
            TreeMap<Long, PendingHostUpdate> ordered = new TreeMap<>();
            for (Map.Entry<Integer, Long> entry : widget.sequences.entrySet()) {
                if (entry.getValue() <= host.lastSequence) continue;
                int kind = entry.getKey();
                PendingHostUpdate update;
                if (kind == ID_PROVIDER_CHANGED) {
                    update = PendingHostUpdate.providerChanged(id, infoFor(widget.provider));
                } else if (kind == ID_VIEWS_UPDATE) {
                    update = PendingHostUpdate.updateAppWidget(id, copy(widget.views));
                } else {
                    update = PendingHostUpdate.viewDataChanged(id, kind);
                }
                ordered.put(entry.getValue(), update);
            }
            out.addAll(ordered.values());
            return;
        }
        out.add(PendingHostUpdate.appWidgetRemoved(id));
    }

    @Override
    public void stopListening(String callingPackage, int hostId) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        synchronized (mLock) {
            ensureLoadedLocked();
            Host host = hostLocked(uidOf(caller), callingPackage, hostId);
            if (host != null) {
                clearCallbacksLocked(host);
                pruneHostLocked(host);
            }
        }
    }

    @Override
    public int allocateAppWidgetId(String callingPackage, int hostId) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        synchronized (mLock) {
            ensureLoadedLocked();
            Host host = lookupOrAddHostLocked(uidOf(caller), callingPackage, hostId);
            // AOSP ensureWidgetCountBeforeAddLocked: the host's oldest widgets make room.
            while (host.widgets.size() >= MAX_WIDGETS_PER_HOST) {
                deleteWidgetLocked(host.widgets.get(0), true);
            }
            Widget widget = new Widget(++mNextId);
            widget.host = host;
            host.widgets.add(widget);
            mWidgets.add(widget);
            saveLocked();
            return widget.id;
        }
    }

    @Override
    public void deleteAppWidgetId(String callingPackage, int appWidgetId) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        synchronized (mLock) {
            ensureLoadedLocked();
            Widget widget = lookupLocked(appWidgetId, caller, callingPackage);
            if (widget == null) return;
            boolean byHost = widget.host != null && widget.host.uid == uidOf(caller)
                    && widget.host.packageName.equals(callingPackage);
            deleteWidgetLocked(widget, !byHost);
            saveLocked();
        }
    }

    @Override
    public void deleteHost(String callingPackage, int hostId) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        synchronized (mLock) {
            ensureLoadedLocked();
            Host host = hostLocked(uidOf(caller), callingPackage, hostId);
            if (host == null) return;
            deleteHostLocked(host);
            saveLocked();
        }
    }

    @Override
    public void deleteAllHosts() {
        ApkPackage caller = caller();
        int uid = uidOf(caller);
        synchronized (mLock) {
            ensureLoadedLocked();
            boolean changed = false;
            for (Host host : new ArrayList<>(mHosts)) {
                if (host.uid == uid) {
                    deleteHostLocked(host);
                    changed = true;
                }
            }
            if (changed) saveLocked();
        }
    }

    @Override
    public RemoteViews getAppWidgetViews(String callingPackage, int appWidgetId) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        synchronized (mLock) {
            ensureLoadedLocked();
            Widget widget = lookupLocked(appWidgetId, caller, callingPackage);
            return widget == null ? null : copy(widget.views);
        }
    }

    @Override
    public int[] getAppWidgetIdsForHost(String callingPackage, int hostId) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        synchronized (mLock) {
            ensureLoadedLocked();
            Host host = hostLocked(uidOf(caller), callingPackage, hostId);
            return host == null ? new int[0] : ids(host.widgets);
        }
    }

    /** Only visibility tracking (AppOps' widget visibility) in AOSP: nothing to record. */
    @Override
    public void setAppWidgetHidden(String callingPackage, int hostId) {
        requirePackage(caller(), callingPackage);
    }

    @Override
    public IntentSender createAppWidgetConfigIntentSender(String callingPackage, int appWidgetId,
            int intentFlags) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        Intent intent;
        synchronized (mLock) {
            ensureLoadedLocked();
            Widget widget = lookupLocked(appWidgetId, caller, callingPackage);
            if (widget == null) throw new IllegalArgumentException("Bad widget id " + appWidgetId);
            if (widget.provider == null) throw new IllegalArgumentException("Widget not bound " + appWidgetId);
            ComponentName configure = widget.provider.info == null ? null : widget.provider.info.configure;
            intent = new Intent(AppWidgetManager.ACTION_APPWIDGET_CONFIGURE)
                    .putExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, appWidgetId)
                    .setComponent(configure)
                    .setFlags(intentFlags & ~Intent.IMMUTABLE_FLAGS);
            mConfigurePending.put(appWidgetId, SystemClock.elapsedRealtime());
        }
        long identity = Binder.clearCallingIdentity();
        try {
            return mEnv.activitySender(intent);
        } finally {
            Binder.restoreCallingIdentity(identity);
        }
    }

    @Override
    public boolean bindAppWidgetId(String callingPackage, int appWidgetId, int providerProfileId,
            ComponentName providerComponent, Bundle options) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        if (providerProfileId != 0 || providerComponent == null) return false;
        synchronized (mLock) {
            ensureLoadedLocked();
            if (!bindsWidgetsLocked(caller, callingPackage)) return false;
            Widget widget = lookupLocked(appWidgetId, caller, callingPackage);
            if (widget == null) {
                SystemServer.log("appwidget: bad widget id " + appWidgetId);
                return false;
            }
            if (widget.provider != null) {
                SystemServer.log("appwidget: widget " + appWidgetId + " already bound to "
                        + widget.provider.component.flattenToShortString());
                return false;
            }
            Provider provider = mProviders.get(providerComponent);
            if (provider == null || provider.info == null) {
                SystemServer.log("appwidget: no provider " + providerComponent.flattenToShortString());
                return false;
            }
            Bundle stored = options == null ? new Bundle() : new Bundle(options);
            String consentFor = stored.getString(EXTRA_BIND_FOR);
            stored.remove(EXTRA_BIND_FOR);
            boolean ownHost = widget.host != null && widget.host.uid == uidOf(caller)
                    && widget.host.packageName.equals(callingPackage);
            if (caller != null && !ownHost && trustedHostLocked(caller)
                    && !mEnv.callerHolds(Manifest.permission.BIND_APPWIDGET)
                    && (widget.host == null || !widget.host.packageName.equals(consentFor))) {
                // Gesher Widgets binds another app's widget only for that app's own request
                // (ACTION_APPWIDGET_BIND names the requesting host as the consent subject).
                SystemServer.log("appwidget: widget " + appWidgetId + " is not " + consentFor + "'s");
                return false;
            }
            if (widget.host == null) return false;
            // Keep installation publication outside this validation/commit boundary.
            // A provider replaced before its asynchronous callback cannot be rebound
            // using the stale Provider record, even when its UID is reused.
            synchronized (mPm) {
                if (!mPm.validateWidgetBinding(widget.host.packageName, widget.host.owner,
                        provider.owner, provider.component.getClassName())) return false;
                widget.provider = provider;
                widget.options = stored;
                if (!widget.options.containsKey(AppWidgetManager.OPTION_APPWIDGET_HOST_CATEGORY)) {
                    widget.options.putInt(AppWidgetManager.OPTION_APPWIDGET_HOST_CATEGORY,
                            AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN);
                }
                widget.configPending = provider.info.configure != null
                        && (provider.info.widgetFeatures
                                & AppWidgetProviderInfo.WIDGET_FEATURE_CONFIGURATION_OPTIONAL) == 0;
                provider.widgets.add(widget);
                if (provider.widgets.size() == 1) {
                    sendLocked(intent(AppWidgetManager.ACTION_APPWIDGET_ENABLED, provider));
                }
                sendLocked(updateIntent(provider, new int[] {appWidgetId}));
                schedulePeriodicLocked(provider);
                saveLocked();
                SystemServer.log("appwidget: bound " + appWidgetId + " to "
                        + provider.component.flattenToShortString() + " for " + callingPackage);
                return true;
            }
        }
    }

    /**
     * Deprecated with remoteAdapterConversion, which framework.jar has on: AOSP throws, and
     * providers' collections reach hosts as RemoteCollectionItems instead.
     */
    @Override
    public boolean bindRemoteViewsService(String callingPackage, int appWidgetId, Intent intent,
            IApplicationThread caller, IBinder activityToken, IServiceConnection connection,
            long flags) {
        throw new UnsupportedOperationException("bindRemoteViewsService is deprecated");
    }

    @Override
    public boolean hasBindAppWidgetPermission(String packageName, int userId) {
        requireModifyBindPermissions(caller());
        synchronized (mLock) {
            ensureLoadedLocked();
            return userId == 0 && hasBindGrantLocked(packageName);
        }
    }

    @Override
    public void setBindAppWidgetPermission(String packageName, int userId, boolean permission) {
        requireModifyBindPermissions(caller());
        synchronized (mLock) {
            ensureLoadedLocked();
            ApkPackage installed = mPm.get(packageName);
            if (userId != 0 || installed == null) return;
            GrantState grant = new GrantState(packageName, installed.uid(), installed.enabledStateOwner());
            boolean changed = permission ? !grant.equals(mBindGrants.put(packageName, grant))
                    : mBindGrants.remove(packageName) != null;
            if (changed) saveLocked();
        }
    }

    @Override
    public void updateAppWidgetOptions(String callingPackage, int appWidgetId, Bundle options) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        if (options == null) return;
        synchronized (mLock) {
            ensureLoadedLocked();
            Widget widget = lookupLocked(appWidgetId, caller, callingPackage);
            if (widget == null) return;
            widget.options.putAll(options);
            if (widget.provider != null) {
                sendLocked(intent(AppWidgetManager.ACTION_APPWIDGET_OPTIONS_CHANGED, widget.provider)
                        .putExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, widget.id)
                        .putExtra(AppWidgetManager.EXTRA_APPWIDGET_OPTIONS, new Bundle(widget.options)));
            }
            saveLocked();
        }
    }

    @Override
    public Bundle getAppWidgetOptions(String callingPackage, int appWidgetId) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        synchronized (mLock) {
            ensureLoadedLocked();
            Widget widget = lookupLocked(appWidgetId, caller, callingPackage);
            return widget == null ? Bundle.EMPTY : new Bundle(widget.options);
        }
    }

    @Override
    public AppWidgetProviderInfo getAppWidgetInfo(String callingPackage, int appWidgetId) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        synchronized (mLock) {
            ensureLoadedLocked();
            Widget widget = lookupLocked(appWidgetId, caller, callingPackage);
            return widget == null || widget.provider == null ? null : infoFor(widget.provider);
        }
    }

    @Override
    public boolean isFirstConfigActivityPending(String callingPackage, int appWidgetId) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        synchronized (mLock) {
            ensureLoadedLocked();
            Widget widget = lookupLocked(appWidgetId, caller, callingPackage);
            return widget != null && widget.configPending;
        }
    }

    @Override
    public void setConfigActivityComplete(int appWidgetId) {
        if (caller() != null) throw new SecurityException("Only system caller allowed");
        synchronized (mLock) {
            ensureLoadedLocked();
            mConfigurePending.remove(appWidgetId);
            Widget widget = widgetLocked(appWidgetId);
            if (widget != null) completeConfigurationLocked(widget);
        }
    }

    private void completeConfigurationLocked(Widget widget) {
        if (!widget.configPending || widget.provider == null) return;
        widget.configPending = false;
        sendLocked(updateIntent(widget.provider, new int[] {widget.id}));
        saveLocked();
    }

    @Override
    public ParceledListSlice<AppWidgetProviderInfo> getInstalledProvidersForProfile(
            int categoryFilter, int profileId, String packageName) {
        ApkPackage caller = caller();
        if (profileId != 0) return null;
        synchronized (mLock) {
            ensureLoadedLocked();
            List<AppWidgetProviderInfo> result = new ArrayList<>();
            for (Provider provider : mProviders.values()) {
                if (provider.info == null) continue;
                if (packageName != null && !packageName.equals(provider.packageName())) continue;
                if ((provider.info.widgetCategory & categoryFilter) == 0) continue;
                if (caller != null && !caller.packageName.equals(provider.packageName())
                        && !mEnv.canSee(caller.packageName, provider.packageName())) continue;
                result.add(infoFor(provider));
            }
            return new ParceledListSlice<>(result);
        }
    }

    @Override
    public int[] getAppWidgetIds(ComponentName provider) {
        ApkPackage caller = caller();
        requirePackage(caller, provider.getPackageName());
        synchronized (mLock) {
            ensureLoadedLocked();
            Provider p = mProviders.get(provider);
            return p == null || caller != null && p.uid != caller.uid() ? new int[0] : ids(p.widgets);
        }
    }

    @Override
    public boolean isBoundWidgetPackage(String packageName, int userId) {
        if (caller() != null) throw new SecurityException("Only the system process can call this");
        synchronized (mLock) {
            ensureLoadedLocked();
            for (Widget widget : mWidgets) {
                if (widget.provider != null && widget.provider.packageName().equals(packageName)) {
                    return true;
                }
            }
            return false;
        }
    }

    @Override
    public void notifyProviderInheritance(ComponentName[] componentNames) {
        ApkPackage caller = caller();
        if (componentNames == null) return;
        synchronized (mLock) {
            for (ComponentName name : componentNames) {
                if (name == null) continue;
                requirePackage(caller, name.getPackageName());
                mExtendsProvider.add(name);
            }
        }
    }

    @Override
    public int getMaxBitmapMemory() {
        return maxBitmapMemory();
    }

    /** AOSP computeMaximumWidgetBitmapMemory: 1.5 screens of ARGB_8888 pixels. */
    static int maxBitmapMemory() {
        return 6 * 1080 * 2400;
    }

    // --- IAppWidgetService: providers ---------------------------------------------------------

    @Override
    public void updateAppWidgetIds(String callingPackage, int[] appWidgetIds, RemoteViews views) {
        updateViews(callingPackage, appWidgetIds, views, false);
    }

    @Override
    public void partiallyUpdateAppWidgetIds(String callingPackage, int[] appWidgetIds,
            RemoteViews views) {
        updateViews(callingPackage, appWidgetIds, views, true);
    }

    private void updateViews(String callingPackage, int[] appWidgetIds, RemoteViews views,
            boolean partially) {
        if (appWidgetIds == null || appWidgetIds.length == 0) return;
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        checkUris(views, uidOf(caller));
        synchronized (mLock) {
            ensureLoadedLocked();
            for (int id : appWidgetIds) {
                Widget widget = lookupLocked(id, caller, callingPackage);
                if (widget != null) updateInstanceLocked(widget, views, partially, caller);
            }
        }
    }

    @Override
    public void updateAppWidgetProvider(ComponentName provider, RemoteViews views) {
        ApkPackage caller = caller();
        requirePackage(caller, provider.getPackageName());
        checkUris(views, uidOf(caller));
        synchronized (mLock) {
            ensureLoadedLocked();
            Provider p = mProviders.get(provider);
            if (p == null || caller != null && p.uid != caller.uid()) {
                SystemServer.log("appwidget: provider doesn't exist " + provider.flattenToShortString());
                return;
            }
            for (Widget widget : new ArrayList<>(p.widgets)) {
                updateInstanceLocked(widget, views, false, caller);
            }
        }
    }

    @Override
    public void updateAppWidgetProviderInfo(ComponentName provider, String metadataKey) {
        ApkPackage caller = caller();
        requirePackage(caller, provider.getPackageName());
        synchronized (mLock) {
            ensureLoadedLocked();
            Provider p = mProviders.get(provider);
            if (p == null || caller != null && p.uid != caller.uid()) {
                throw new IllegalArgumentException(provider + " is not a valid AppWidget provider");
            }
            if (Objects.equals(p.infoTag, metadataKey)) return;
            AppWidgetProviderInfo info = parse(p.receiver, metadataKey == null
                    ? AppWidgetManager.META_DATA_APPWIDGET_PROVIDER : metadataKey);
            if (info == null) {
                throw new IllegalArgumentException("Unable to parse " + metadataKey
                        + " meta-data to a valid AppWidget provider");
            }
            p.info = info;
            p.infoTag = metadataKey;
            for (Widget widget : p.widgets) {
                providerChangedLocked(widget);
                updateInstanceLocked(widget, widget.views, false, null);
            }
            notifyProvidersChangedLocked();
            saveLocked();
        }
    }

    @Override
    public void notifyAppWidgetViewDataChanged(String callingPackage, int[] appWidgetIds, int viewId) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        if (appWidgetIds == null || appWidgetIds.length == 0) return;
        if (viewId == ID_VIEWS_UPDATE || viewId == ID_PROVIDER_CHANGED) return;
        synchronized (mLock) {
            ensureLoadedLocked();
            for (int id : appWidgetIds) {
                Widget widget = lookupLocked(id, caller, callingPackage);
                if (widget == null) continue;
                long sequence = ++mSequence;
                widget.sequences.put(viewId, sequence);
                Host host = widget.host;
                IAppWidgetHost callbacks = host == null ? null : host.callbacks;
                if (callbacks == null || widget.provider == null) continue;
                dispatch(host, callbacks, sequence, () -> callbacks.viewDataChanged(id, viewId));
            }
        }
    }

    @Override
    public boolean isRequestPinAppWidgetSupported() {
        synchronized (mLock) {
            return mTrustedHost != null && trustedHostLocked(mPm.get(HOST_PACKAGE));
        }
    }

    /**
     * The pin request goes to Gesher Widgets as LauncherApps' ACTION_CONFIRM_PIN_APPWIDGET
     * with a real PinItemRequest, as ShortcutService sends it to the default launcher; the
     * user confirms or declines there. Only the provider's own app, in the foreground, may
     * ask; the result IntentSender is sent once the host has bound the widget.
     */
    @Override
    public boolean requestPinAppWidget(String callingPackage, ComponentName componentName,
            Bundle extras, IntentSender resultSender) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        Objects.requireNonNull(componentName, "provider");
        AppWidgetProviderInfo info;
        synchronized (mLock) {
            ensureLoadedLocked();
            if (caller != null && !caller.packageName.equals(componentName.getPackageName())) {
                ApkPackage owner = mPm.get(componentName.getPackageName());
                if (owner == null || owner.uid() != caller.uid()) return false;
            }
            Provider provider = mProviders.get(componentName);
            if (provider == null || provider.info == null) return false;
            if ((provider.info.widgetCategory & AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN) == 0) {
                return false;
            }
            if (!isRequestPinAppWidgetSupported()) return false;
            info = infoFor(provider);
        }
        if (caller != null && !mEnv.foreground(caller.uid())) {
            throw new IllegalStateException(
                    "Calling application must have a foreground activity or a foreground service");
        }
        PinRequest request = new PinRequest(info, extras == null ? null : new Bundle(extras),
                resultSender);
        Intent confirm = new Intent(LauncherApps.ACTION_CONFIRM_PIN_APPWIDGET)
                .setComponent(new ComponentName(HOST_PACKAGE, CONFIRM_PIN_ACTIVITY))
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS)
                .putExtra(LauncherApps.EXTRA_PIN_ITEM_REQUEST, new LauncherApps.PinItemRequest(
                        request, LauncherApps.PinItemRequest.REQUEST_TYPE_APPWIDGET));
        long identity = Binder.clearCallingIdentity();
        try {
            int result = mEnv.startActivity(confirm);
            if (result < ActivityManager.START_SUCCESS) {
                SystemServer.log("appwidget: pin confirmation did not start (" + result + ")");
                return false;
            }
            return true;
        } finally {
            Binder.restoreCallingIdentity(identity);
        }
    }

    /** ShortcutRequestPinProcessor.PinAppWidgetRequestInner, for one request. */
    final class PinRequest extends IPinItemRequest.Stub {
        private final AppWidgetProviderInfo mInfo;
        private final Bundle mExtras;
        private final IntentSender mResult;
        private boolean mAccepted;

        PinRequest(AppWidgetProviderInfo info, Bundle extras, IntentSender result) {
            mInfo = info;
            mExtras = extras;
            mResult = result;
        }

        private void requireHost() {
            ApkPackage caller = caller();
            synchronized (mLock) {
                if (!trustedHostLocked(caller)) {
                    throw new SecurityException("Only the device's widget host may answer");
                }
            }
        }

        @Override public boolean isValid() {
            synchronized (mLock) {
                return !mAccepted && mProviders.get(mInfo.provider) != null;
            }
        }

        @Override public AppWidgetProviderInfo getAppWidgetProviderInfo() { return mInfo; }

        @Override public ShortcutInfo getShortcutInfo() { return null; }

        @Override public Bundle getExtras() { return mExtras; }

        /**
         * The host bound a widget of this provider and gives its id in {@code options}
         * (EXTRA_APPWIDGET_ID); the app's result IntentSender then reports it.
         */
        @Override public boolean accept(Bundle options) {
            requireHost();
            int id = options == null ? AppWidgetManager.INVALID_APPWIDGET_ID
                    : options.getInt(AppWidgetManager.EXTRA_APPWIDGET_ID,
                            AppWidgetManager.INVALID_APPWIDGET_ID);
            synchronized (mLock) {
                if (mAccepted) return false;
                Widget widget = widgetLocked(id);
                if (widget == null || widget.provider == null
                        || !widget.provider.component.equals(mInfo.provider)
                        || widget.host == null || !HOST_PACKAGE.equals(widget.host.packageName)) {
                    return false;
                }
                mAccepted = true;
            }
            if (mResult != null) {
                Intent fillIn = new Intent();
                fillIn.putExtras(options);
                long identity = Binder.clearCallingIdentity();
                try {
                    mEnv.send(mResult, fillIn);
                } catch (RuntimeException failure) {
                    SystemServer.log("appwidget: pin result not delivered: " + failure);
                } finally {
                    Binder.restoreCallingIdentity(identity);
                }
            }
            return true;
        }
    }

    // --- generated previews and events --------------------------------------------------------

    @Override
    public boolean setWidgetPreview(ComponentName providerComponent, int widgetCategories,
            RemoteViews preview) {
        ApkPackage caller = caller();
        requirePackage(caller, providerComponent.getPackageName());
        validCategories(widgetCategories);
        Objects.requireNonNull(preview, "preview");
        synchronized (mLock) {
            ensureLoadedLocked();
            Provider provider = ownProviderLocked(providerComponent, caller);
            long now = SystemClock.elapsedRealtime();
            while (!provider.previewCalls.isEmpty()
                    && now - provider.previewCalls.peekFirst() >= PREVIEW_INTERVAL_MS) {
                provider.previewCalls.pollFirst();
            }
            if (provider.previewCalls.size() >= PREVIEW_CALLS_PER_INTERVAL) return false;
            provider.previewCalls.addLast(now);
            for (int category : categories(widgetCategories)) {
                provider.previews.put(category, new RemoteViews(preview));
            }
            notifyProvidersChangedLocked();
            return true;
        }
    }

    @Override
    public RemoteViews getWidgetPreview(String callingPackage, ComponentName providerComponent,
            int profileId, int widgetCategory) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        validCategories(widgetCategory);
        if (profileId != 0) return null;
        synchronized (mLock) {
            ensureLoadedLocked();
            Provider provider = mProviders.get(providerComponent);
            if (provider == null) return null;
            boolean own = caller == null || provider.uid == caller.uid();
            if (!own && (!bindsWidgetsLocked(caller, callingPackage)
                    || !mEnv.canSee(callingPackage, provider.packageName()))) return null;
            for (int category : categories(widgetCategory)) {
                RemoteViews views = provider.previews.get(category);
                if (views != null) return copy(views);
            }
            return null;
        }
    }

    @Override
    public void removeWidgetPreview(ComponentName providerComponent, int widgetCategories) {
        ApkPackage caller = caller();
        requirePackage(caller, providerComponent.getPackageName());
        validCategories(widgetCategories);
        synchronized (mLock) {
            ensureLoadedLocked();
            Provider provider = ownProviderLocked(providerComponent, caller);
            boolean changed = false;
            for (int category : categories(widgetCategories)) {
                changed |= provider.previews.remove(category) != null;
            }
            if (changed) notifyProvidersChangedLocked();
        }
    }

    private Provider ownProviderLocked(ComponentName component, ApkPackage caller) {
        Provider provider = mProviders.get(component);
        if (provider == null || caller != null && provider.uid != caller.uid()) {
            throw new IllegalArgumentException(component + " is not a valid AppWidget provider");
        }
        return provider;
    }

    private static void validCategories(int categories) {
        int all = AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN
                | AppWidgetProviderInfo.WIDGET_CATEGORY_KEYGUARD
                | AppWidgetProviderInfo.WIDGET_CATEGORY_SEARCHBOX
                | AppWidgetProviderInfo.WIDGET_CATEGORY_NOT_KEYGUARD;
        if (categories == 0 || (categories & ~all) != 0) {
            throw new IllegalArgumentException("Invalid widget category combination: " + categories);
        }
    }

    private static List<Integer> categories(int mask) {
        List<Integer> result = new ArrayList<>();
        for (int bit = 1; bit != 0 && bit <= mask; bit <<= 1) if ((mask & bit) != 0) result.add(bit);
        return result;
    }

    /** Hosts report what the user did with widgets; providers read their own back. */
    @Override
    public void reportWidgetEvents(String callingPackage, AppWidgetEvent[] events) {
        ApkPackage caller = caller();
        requirePackage(caller, callingPackage);
        if (events == null) return;
        synchronized (mLock) {
            ensureLoadedLocked();
            for (AppWidgetEvent event : events) {
                if (event == null) continue;
                Widget widget = lookupLocked(event.getAppWidgetId(), caller, callingPackage);
                if (widget == null || widget.provider == null) return;
                mEvents.addLast(new ReportedEvent(widget.provider.packageName(), event));
                while (mEvents.size() > MAX_EVENTS) mEvents.pollFirst();
            }
        }
    }

    @Override
    public ParceledListSlice<AppWidgetEvent> queryAppWidgetEvents(String callingPackage,
            long beginTime, long endTime) {
        requirePackage(caller(), callingPackage);
        synchronized (mLock) {
            List<AppWidgetEvent> result = new ArrayList<>();
            for (ReportedEvent reported : mEvents) {
                long end = reported.event.getEnd().toEpochMilli();
                if (reported.providerPackage.equals(callingPackage) && end >= beginTime
                        && end < endTime) {
                    result.add(reported.event);
                }
            }
            return new ParceledListSlice<>(result);
        }
    }

    /** AOSP notes the tap for usage statistics and AppOps visibility only. */
    @Override
    public void noteAppWidgetTapped(String callingPackage, int appWidgetId) {
        requirePackage(caller(), callingPackage);
    }

    // --- updates to hosts -------------------------------------------------------------------

    private void updateInstanceLocked(Widget widget, RemoteViews views, boolean partially,
            ApkPackage caller) {
        if (widget.provider == null || widget.host == null) return;
        if (partially && widget.views != null) {
            if (views == null) return;
            widget.views.mergeRemoteViews(views);
        } else {
            // A partial update of a widget without views becomes its views, as in AOSP.
            widget.views = views == null ? null : new RemoteViews(views);
        }
        long usage;
        if (caller != null && widget.views != null
                && (usage = widget.views.estimateMemoryUsage()) > maxBitmapMemory()) {
            widget.views = null;
            throw new IllegalArgumentException("RemoteViews for widget update exceeds maximum bitmap"
                    + " memory usage (used: " + usage + ", max: " + maxBitmapMemory() + ")");
        }
        long sequence = ++mSequence;
        widget.sequences.put(ID_VIEWS_UPDATE, sequence);
        Host host = widget.host;
        IAppWidgetHost callbacks = host.callbacks;
        if (callbacks == null) return;
        int id = widget.id;
        RemoteViews update = widget.views == null ? null : new RemoteViews(widget.views);
        if (update != null) update.setProviderInstanceId(sequence);
        if (update != null && update.isLegacyListRemoteViews()) {
            dispatch(host, callbacks, sequence, () -> callbacks.updateAppWidgetDeferred(id));
        } else {
            dispatch(host, callbacks, sequence, () -> callbacks.updateAppWidget(id, update));
        }
    }

    private void providerChangedLocked(Widget widget) {
        long sequence = ++mSequence;
        widget.sequences.clear();
        widget.sequences.put(ID_PROVIDER_CHANGED, sequence);
        Host host = widget.host;
        IAppWidgetHost callbacks = host == null ? null : host.callbacks;
        if (callbacks == null || widget.provider == null) return;
        int id = widget.id;
        AppWidgetProviderInfo info = infoFor(widget.provider);
        dispatch(host, callbacks, sequence, () -> callbacks.providerChanged(id, info));
    }

    private void removedLocked(Widget widget) {
        long sequence = ++mSequence;
        widget.sequences.clear();
        Host host = widget.host;
        IAppWidgetHost callbacks = host == null ? null : host.callbacks;
        if (callbacks == null) return;
        int id = widget.id;
        dispatch(host, callbacks, sequence, () -> callbacks.appWidgetRemoved(id));
    }

    private void notifyProvidersChangedLocked() {
        for (Host host : mHosts) {
            IAppWidgetHost callbacks = host.callbacks;
            if (callbacks == null) continue;
            dispatch(host, callbacks, -1, callbacks::providersChanged);
        }
    }

    private interface Call { void run() throws RemoteException; }

    private void dispatch(Host host, IAppWidgetHost callbacks, long sequence, Call call) {
        mDispatch.execute(() -> {
            try {
                call.run();
                if (sequence >= 0) {
                    synchronized (mLock) {
                        if (sequence > host.lastSequence) host.lastSequence = sequence;
                    }
                }
            } catch (RemoteException | RuntimeException failure) {
                // The host is gone: it gets what it missed with its next startListening.
                synchronized (mLock) {
                    if (host.callbacks == callbacks) clearCallbacksLocked(host);
                }
            }
        });
    }

    // --- broadcasts and periodic updates ------------------------------------------------------

    private static Intent intent(String action, Provider provider) {
        return new Intent(action).setComponent(provider.component);
    }

    private static Intent updateIntent(Provider provider, int[] ids) {
        return intent(AppWidgetManager.ACTION_APPWIDGET_UPDATE, provider)
                .putExtra(AppWidgetManager.EXTRA_APPWIDGET_IDS, ids);
    }

    private void sendLocked(Intent intent) {
        mDispatch.execute(() -> {
            try {
                mEnv.broadcast(intent);
            } catch (RuntimeException failure) {
                SystemServer.log("appwidget: " + intent.getAction() + " to "
                        + intent.getComponent().flattenToShortString() + " failed: " + failure);
            }
        });
    }

    /** registerForBroadcastsLocked: UPDATE every max(updatePeriodMillis, 30 minutes). */
    private void schedulePeriodicLocked(Provider provider) {
        long period = provider.info == null || provider.info.updatePeriodMillis <= 0 ? 0
                : Math.max(provider.info.updatePeriodMillis, MIN_UPDATE_PERIOD_MS);
        if (provider.periodic != null && provider.periodMs == period) return;
        cancelPeriodicLocked(provider);
        if (period == 0 || provider.widgets.isEmpty()) return;
        provider.periodMs = period;
        provider.periodic = mEnv.repeat(() -> {
            synchronized (mLock) {
                if (mProviders.get(provider.component) != provider || provider.widgets.isEmpty()) return;
                sendLocked(updateIntent(provider, ids(provider.widgets)));
            }
        }, period);
    }

    private void cancelPeriodicLocked(Provider provider) {
        Runnable cancel = provider.periodic;
        provider.periodic = null;
        provider.periodMs = 0;
        if (cancel != null) cancel.run();
    }

    // --- deletion ---------------------------------------------------------------------------

    /**
     * Deletes the widget. {@code notifyHost}: the host did not delete it itself (the
     * provider did, or the host's widget limit), so it is told the id was removed.
     */
    private void deleteWidgetLocked(Widget widget, boolean notifyHost) {
        Host host = widget.host;
        if (host != null) {
            host.widgets.remove(widget);
            pruneHostLocked(host);
        }
        mWidgets.remove(widget);
        mConfigurePending.remove(widget.id);
        if (notifyHost) {
            removedLocked(widget);
        } else {
            widget.sequences.clear();
        }
        Provider provider = widget.provider;
        if (provider != null) {
            provider.widgets.remove(widget);
            sendLocked(intent(AppWidgetManager.ACTION_APPWIDGET_DELETED, provider)
                    .putExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, widget.id));
            if (provider.widgets.isEmpty()) {
                cancelPeriodicLocked(provider);
                sendLocked(intent(AppWidgetManager.ACTION_APPWIDGET_DISABLED, provider));
            }
        }
    }

    /** The host itself, or its package, is going: it is not told about each widget. */
    private void deleteHostLocked(Host host) {
        for (Widget widget : new ArrayList<>(host.widgets)) deleteWidgetLocked(widget, false);
        mHosts.remove(host);
        clearCallbacksLocked(host);
    }

    /** The host stops listening: its callbacks are dropped and no longer watched for death. */
    private static void clearCallbacksLocked(Host host) {
        if (host.callbacks != null && host.death != null) {
            try {
                host.callbacks.asBinder().unlinkToDeath(host.death, 0);
            } catch (java.util.NoSuchElementException alreadyGone) {
                // The binder already dropped the link (it died): nothing is left to unlink.
            }
        }
        host.callbacks = null;
        host.death = null;
    }

    private void pruneHostLocked(Host host) {
        if (host.widgets.isEmpty() && host.callbacks == null) mHosts.remove(host);
    }

    /** The provider is gone: its widgets are removed from their hosts, no broadcast to it. */
    private void deleteProviderLocked(Provider provider) {
        for (Widget widget : new ArrayList<>(provider.widgets)) {
                // AOSP deleteWidgetsLocked: the host first gets empty views, so it stops
            // showing the provider's RemoteViews and their PendingIntents at once.
            updateInstanceLocked(widget, null, false, null);
            provider.widgets.remove(widget);
            widget.views = null;
            Host host = widget.host;
            if (host != null) {
                host.widgets.remove(widget);
                pruneHostLocked(host);
            }
            mWidgets.remove(widget);
            mConfigurePending.remove(widget.id);
            removedLocked(widget);
            widget.provider = null;
        }
        cancelPeriodicLocked(provider);
        mProviders.remove(provider.component);
    }

    // --- providers --------------------------------------------------------------------------

    private void ensureLoadedLocked() {
        if (mLoaded) return;
        mLoaded = true;
        for (ResolveInfo resolve : receivers(null)) addProviderLocked(resolve);
        load();
        refreshBoundLocked();
    }

    private List<ResolveInfo> receivers(String packageName) {
        Intent intent = new Intent(AppWidgetManager.ACTION_APPWIDGET_UPDATE);
        if (packageName != null) intent.setPackage(packageName);
        long identity = Binder.clearCallingIdentity();
        try {
            return mPm.receivers(intent, null, PackageManager.GET_META_DATA);
        } finally {
            Binder.restoreCallingIdentity(identity);
        }
    }

    private Provider addProviderLocked(ResolveInfo resolve) {
        ActivityInfo receiver = resolve.activityInfo;
        if (receiver == null || receiver.metaData == null
                || receiver.metaData.getInt(AppWidgetManager.META_DATA_APPWIDGET_PROVIDER) == 0) {
            return null;
        }
        ApkPackage owner = mPm.get(receiver.packageName);
        if (owner == null) return null;
        AppWidgetProviderInfo info = parse(receiver, AppWidgetManager.META_DATA_APPWIDGET_PROVIDER);
        if (info == null) return null;
        ComponentName component = new ComponentName(receiver.packageName, receiver.name);
        Provider provider = new Provider(component);
        provider.uid = owner.uid();
        provider.owner = owner;
        provider.receiver = receiver;
        provider.info = info;
        mProviders.put(component, provider);
        return provider;
    }

    /** updateProvidersForPackageLocked: add, refresh and prune a package's providers. */
    private boolean refreshProvidersLocked(String packageName) {
        boolean changed = false;
        Set<ComponentName> keep = new HashSet<>();
        ApkPackage owner = mPm.get(packageName);
        for (ResolveInfo resolve : owner == null ? List.<ResolveInfo>of() : receivers(packageName)) {
            ActivityInfo receiver = resolve.activityInfo;
            if (receiver == null || !packageName.equals(receiver.packageName)) continue;
            ComponentName component = new ComponentName(receiver.packageName, receiver.name);
            Provider existing = mProviders.get(component);
            if (existing == null) {
                if (addProviderLocked(resolve) != null) {
                    keep.add(component);
                    changed = true;
                }
                continue;
            }
            if (receiver.metaData == null
                    || receiver.metaData.getInt(AppWidgetManager.META_DATA_APPWIDGET_PROVIDER) == 0) {
                continue;
            }
            if (!java.util.Objects.equals(existing.owner.enabledStateOwner(), owner.enabledStateOwner())) {
                deleteProviderLocked(existing);
                if (addProviderLocked(resolve) != null) keep.add(component);
                changed = true;
                continue;
            }
            String key = existing.infoTag != null && receiver.metaData.getInt(existing.infoTag) != 0
                    ? existing.infoTag : AppWidgetManager.META_DATA_APPWIDGET_PROVIDER;
            AppWidgetProviderInfo info = parse(receiver, key);
            if (info == null) continue;
            keep.add(component);
            changed = true;
            boolean replaced = existing.owner != owner;
            existing.owner = owner;
            existing.uid = owner.uid();
            existing.receiver = receiver;
            existing.info = info;
            if (!key.equals(existing.infoTag)) existing.infoTag = null;
            if (replaced) {
                existing.previews.clear();
                existing.previewCalls.clear();
            }
            if (!existing.widgets.isEmpty()) {
                cancelPeriodicLocked(existing);
                schedulePeriodicLocked(existing);
                for (Widget widget : existing.widgets) {
                    widget.views = null;
                    providerChangedLocked(widget);
                }
                sendLocked(updateIntent(existing, ids(existing.widgets)));
            }
        }
        for (Provider provider : new ArrayList<>(mProviders.values())) {
            if (provider.packageName().equals(packageName) && !keep.contains(provider.component)) {
                deleteProviderLocked(provider);
                changed = true;
            }
        }
        return changed;
    }

    /**
     * parseAppWidgetProviderInfo, from the provider's own resources. Dimensions stay the
     * raw complex values; AppWidgetManager converts them in the host's process.
     */
    static AppWidgetProviderInfo parse(ActivityInfo receiver, String metadataKey) {
        if (receiver == null || receiver.metaData == null) return null;
        int resource = receiver.metaData.getInt(metadataKey);
        if (resource == 0) return null;
        ApplicationInfo app = receiver.applicationInfo;
        try (AssetManager assets = new AssetManager()) {
            if (assets.addAssetPath(app.sourceDir) == 0) return null;
            if (app.splitSourceDirs != null) {
                for (String split : app.splitSourceDirs) {
                    if (assets.addAssetPath(split) == 0) return null;
                }
            }
            DisplayMetrics metrics = new DisplayMetrics();
            metrics.setToDefaults();
            Configuration config = new Configuration(Resources.getSystem().getConfiguration());
            Resources res = new Resources(assets, metrics, config);
            try (XmlResourceParser xml = res.getXml(resource)) {
                int event;
                do {
                    event = xml.next();
                } while (event != XmlPullParser.END_DOCUMENT && event != XmlPullParser.START_TAG);
                if (event != XmlPullParser.START_TAG || !"appwidget-provider".equals(xml.getName())) {
                    SystemServer.log("appwidget: " + receiver.packageName + "/" + receiver.name
                            + " meta-data does not start with appwidget-provider");
                    return null;
                }
                AppWidgetProviderInfo info = new AppWidgetProviderInfo();
                info.provider = new ComponentName(receiver.packageName, receiver.name);
                info.providerInfo = receiver;
                TypedArray a = res.obtainAttributes(xml,
                        com.android.internal.R.styleable.AppWidgetProviderInfo);
                try {
                    TypedValue value = a.peekValue(com.android.internal.R.styleable.AppWidgetProviderInfo_minWidth);
                    info.minWidth = value != null ? value.data : 0;
                    value = a.peekValue(com.android.internal.R.styleable.AppWidgetProviderInfo_minHeight);
                    info.minHeight = value != null ? value.data : 0;
                    value = a.peekValue(com.android.internal.R.styleable.AppWidgetProviderInfo_minResizeWidth);
                    info.minResizeWidth = value != null ? value.data : info.minWidth;
                    value = a.peekValue(com.android.internal.R.styleable.AppWidgetProviderInfo_minResizeHeight);
                    info.minResizeHeight = value != null ? value.data : info.minHeight;
                    value = a.peekValue(com.android.internal.R.styleable.AppWidgetProviderInfo_maxResizeWidth);
                    info.maxResizeWidth = value != null ? value.data : 0;
                    value = a.peekValue(com.android.internal.R.styleable.AppWidgetProviderInfo_maxResizeHeight);
                    info.maxResizeHeight = value != null ? value.data : 0;
                    info.targetCellWidth = a.getInt(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_targetCellWidth, 0);
                    info.targetCellHeight = a.getInt(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_targetCellHeight, 0);
                    info.updatePeriodMillis = a.getInt(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_updatePeriodMillis, 0);
                    info.initialLayout = a.getResourceId(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_initialLayout, 0);
                    info.initialKeyguardLayout = a.getResourceId(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_initialKeyguardLayout, 0);
                    String configure = a.getString(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_configure);
                    if (configure != null) {
                        info.configure = new ComponentName(receiver.packageName, configure);
                    }
                    info.previewImage = a.getResourceId(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_previewImage, 0);
                    info.previewLayout = a.getResourceId(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_previewLayout, 0);
                    info.autoAdvanceViewId = a.getResourceId(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_autoAdvanceViewId,
                            View.NO_ID);
                    info.resizeMode = a.getInt(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_resizeMode,
                            AppWidgetProviderInfo.RESIZE_NONE);
                    info.widgetCategory = a.getInt(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_widgetCategory,
                            AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN);
                    info.widgetFeatures = a.getInt(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_widgetFeatures, 0);
                    info.descriptionRes = a.getResourceId(
                            com.android.internal.R.styleable.AppWidgetProviderInfo_description, 0);
                } finally {
                    a.recycle();
                }
                info.label = label(res, receiver);
                info.icon = receiver.getIconResource();
                return info;
            }
        } catch (Exception failure) {
            SystemServer.log("appwidget: invalid metadata for " + receiver.packageName + "/"
                    + receiver.name + " (" + failure.getClass().getSimpleName() + ")");
            return null;
        }
    }

    /** ComponentInfo.loadLabel, from the provider's resources. */
    private static String label(Resources res, ActivityInfo receiver) {
        try {
            if (receiver.nonLocalizedLabel != null) return receiver.nonLocalizedLabel.toString();
            if (receiver.labelRes != 0) return res.getText(receiver.labelRes).toString();
            ApplicationInfo app = receiver.applicationInfo;
            if (app != null && app.nonLocalizedLabel != null) return app.nonLocalizedLabel.toString();
            if (app != null && app.labelRes != 0) return res.getText(app.labelRes).toString();
        } catch (Resources.NotFoundException ignored) {
            // Fall back to the class name, as loadLabel does.
        }
        return receiver.name;
    }

    private AppWidgetProviderInfo infoFor(Provider provider) {
        if (provider == null || provider.info == null) return null;
        AppWidgetProviderInfo info = provider.info.clone();
        int categories = 0;
        for (int category : provider.previews.keySet()) categories |= category;
        info.generatedPreviewCategories = categories;
        info.isExtendedFromAppWidgetProvider = mExtendsProvider.contains(provider.component);
        return info;
    }

    // --- RemoteViews ------------------------------------------------------------------------

    private static RemoteViews copy(RemoteViews views) {
        return views == null ? null : new RemoteViews(views);
    }

    /** checkRemoteViewsUris: content the provider can read, resources, nothing else. */
    private void checkUris(RemoteViews views, int uid) {
        if (views == null || uid == Process.SYSTEM_UID) return;
        views.visitUris(uri -> {
            String scheme = uri.getScheme();
            if (ContentResolver.SCHEME_ANDROID_RESOURCE.equals(scheme)) return;
            if (ContentResolver.SCHEME_CONTENT.equals(scheme)) {
                if (!mEnv.canRead(uri, uid)) {
                    throw new SecurityException("Provider uid " + uid + " cannot access URI " + uri);
                }
                return;
            }
            throw new SecurityException("Disallowed URI " + uri + " in RemoteViews.");
        });
    }

    private static int[] ids(List<Widget> widgets) {
        int[] ids = new int[widgets.size()];
        for (int i = 0; i < ids.length; i++) ids[i] = widgets.get(i).id;
        return ids;
    }

    // --- persistence ------------------------------------------------------------------------

    /** The providers' packages with bound widgets, readable without {@link #mLock}. */
    private volatile Set<String> mBoundPackages = Set.of();

    /**
     * Whether a host has bound a widget of the package's (AOSP isBoundWidgetPackage); the
     * activity manager asks it, under its own locks, whether to keep the process a while.
     */
    boolean hasBoundWidgets(String packageName) {
        return packageName != null && mBoundPackages.contains(packageName);
    }

    private void refreshBoundLocked() {
        Set<String> bound = new HashSet<>();
        for (Widget widget : mWidgets) {
            if (widget.provider != null) bound.add(widget.provider.packageName());
        }
        mBoundPackages = Set.copyOf(bound);
    }

    private void saveLocked() {
        refreshBoundLocked();
        if (mFile == null || mSaveQueued) return;
        mSaveQueued = true;
        mDispatch.execute(() -> {
            Snapshot snapshot;
            synchronized (mLock) {
                mSaveQueued = false;
                snapshot = snapshotLocked();
            }
            try {
                write(snapshot);
            } catch (Exception failure) {
                SystemServer.log("appwidget: state not saved: " + failure);
            }
        });
    }

    private record GrantState(String packageName, int uid, String owner) { }

    private record HostState(String packageName, int uid, int hostId, String owner) { }

    private record WidgetState(int id, int host, String provider, int providerUid, String providerOwner,
            boolean configPending, Bundle options) { }

    private record ProviderState(String tag, String owner) { }

    private record Snapshot(int nextId, List<GrantState> grants, List<HostState> hosts,
            List<WidgetState> widgets, Map<String, ProviderState> infoTags) { }

    private Snapshot snapshotLocked() {
        List<HostState> hosts = new ArrayList<>();
        Map<Host, Integer> index = new HashMap<>();
        for (Host host : mHosts) {
            index.put(host, hosts.size());
            hosts.add(new HostState(host.packageName, host.uid, host.hostId, host.owner));
        }
        List<WidgetState> widgets = new ArrayList<>();
        for (Widget widget : mWidgets) {
            Integer host = widget.host == null ? null : index.get(widget.host);
            if (host == null) continue;
            widgets.add(new WidgetState(widget.id, host,
                    widget.provider == null ? null : widget.provider.component.flattenToString(),
                    widget.provider == null ? -1 : widget.provider.uid,
                    widget.provider == null ? null : widget.provider.owner.enabledStateOwner(), widget.configPending,
                    new Bundle(widget.options)));
        }
        Map<String, ProviderState> tags = new TreeMap<>();
        for (Provider provider : mProviders.values()) {
            if (provider.infoTag != null) tags.put(provider.component.flattenToString(),
                    new ProviderState(provider.infoTag, provider.owner.enabledStateOwner()));
        }
        return new Snapshot(mNextId, new ArrayList<>(mBindGrants.values()), hosts, widgets, tags);
    }

    private void write(Snapshot state) throws IOException {
        FileOutputStream stream = null;
        try {
            mFile.getBaseFile().getParentFile().mkdirs();
            stream = mFile.startWrite();
            TypedXmlSerializer xml = Xml.resolveSerializer(stream);
            xml.startDocument(null, true);
            xml.startTag(null, "gs");
            xml.attributeInt(null, "version", 2);
            xml.attributeInt(null, "nextId", state.nextId);
            for (GrantState grant : state.grants) {
                xml.startTag(null, "grant");
                xml.attribute(null, "pkg", grant.packageName);
                xml.attributeInt(null, "uid", grant.uid);
                xml.attribute(null, "owner", grant.owner);
                xml.endTag(null, "grant");
            }
            for (HostState host : state.hosts) {
                xml.startTag(null, "host");
                xml.attribute(null, "pkg", host.packageName);
                xml.attributeInt(null, "uid", host.uid);
                xml.attributeInt(null, "id", host.hostId);
                xml.attribute(null, "owner", host.owner);
                xml.endTag(null, "host");
            }
            for (Map.Entry<String, ProviderState> tag : state.infoTags.entrySet()) {
                xml.startTag(null, "provider");
                xml.attribute(null, "component", tag.getKey());
                xml.attribute(null, "infoTag", tag.getValue().tag);
                xml.attribute(null, "owner", tag.getValue().owner);
                xml.endTag(null, "provider");
            }
            for (WidgetState widget : state.widgets) {
                xml.startTag(null, "widget");
                xml.attributeInt(null, "id", widget.id);
                xml.attributeInt(null, "host", widget.host);
                if (widget.provider != null) {
                    xml.attribute(null, "provider", widget.provider);
                    xml.attributeInt(null, "providerUid", widget.providerUid);
                    xml.attribute(null, "providerOwner", widget.providerOwner);
                }
                xml.attributeBoolean(null, "configPending", widget.configPending);
                writeOptions(xml, widget.options);
                xml.endTag(null, "widget");
            }
            xml.endTag(null, "gs");
            xml.endDocument();
            mFile.finishWrite(stream);
        } catch (IOException | RuntimeException failure) {
            if (stream != null) mFile.failWrite(stream);
            throw failure;
        }
    }

    /** Host options are numbers, flags, text and the reported sizes. */
    @SuppressWarnings("deprecation")
    private static void writeOptions(TypedXmlSerializer xml, Bundle options) throws IOException {
        for (String key : new TreeMap<>(asMap(options)).keySet()) {
            Object value = options.get(key);
            if (value instanceof Integer i) {
                option(xml, key, "int", Integer.toString(i));
            } else if (value instanceof Long l) {
                option(xml, key, "long", Long.toString(l));
            } else if (value instanceof Boolean b) {
                option(xml, key, "boolean", Boolean.toString(b));
            } else if (value instanceof Float f) {
                option(xml, key, "float", Float.toString(f));
            } else if (value instanceof String s) {
                option(xml, key, "string", s);
            } else if (value instanceof ArrayList<?> list && AppWidgetManager.OPTION_APPWIDGET_SIZES.equals(key)) {
                xml.startTag(null, "sizes");
                xml.attribute(null, "key", key);
                for (Object item : list) {
                    if (!(item instanceof SizeF size)) continue;
                    xml.startTag(null, "size");
                    xml.attributeFloat(null, "w", size.getWidth());
                    xml.attributeFloat(null, "h", size.getHeight());
                    xml.endTag(null, "size");
                }
                xml.endTag(null, "sizes");
            }
        }
    }

    @SuppressWarnings("deprecation")
    private static Map<String, Object> asMap(Bundle bundle) {
        Map<String, Object> map = new HashMap<>();
        for (String key : bundle.keySet()) map.put(key, bundle.get(key));
        return map;
    }

    private static void option(TypedXmlSerializer xml, String key, String type, String value)
            throws IOException {
        xml.startTag(null, "option");
        xml.attribute(null, "key", key);
        xml.attribute(null, "type", type);
        xml.attribute(null, "value", value);
        xml.endTag(null, "option");
    }

    /** Called with {@link #mLock} held, once, after the providers were discovered. */
    private void load() {
        if (mFile == null) return;
        List<Host> hosts = new ArrayList<>();
        try (FileInputStream stream = mFile.openRead()) {
            TypedXmlPullParser xml = Xml.resolvePullParser(stream);
            int event;
            while ((event = xml.next()) != XmlPullParser.START_TAG) {
                if (event == XmlPullParser.END_DOCUMENT) return;
            }
            if (!"gs".equals(xml.getName())) return;
            // The counter is not authorization. Preserve it even when older
            // consent lacks owner provenance, so discarded IDs are not reused.
            mNextId = Math.max(mNextId, xml.getAttributeInt(null, "nextId", 0));
            if (xml.getAttributeInt(null, "version", -1) != 2) {
                SystemServer.log("appwidget: state lacks proven installation owners; bind widgets again through real consent");
                return;
            }
            int root = xml.getDepth();
            Widget widget = null;
            ArrayList<SizeF> sizes = null;
            String sizesKey = null;
            while ((event = xml.next()) != XmlPullParser.END_DOCUMENT) {
                if (event == XmlPullParser.END_TAG) {
                    if (xml.getDepth() <= root) break;
                    if ("widget".equals(xml.getName())) widget = null;
                    if ("sizes".equals(xml.getName()) && widget != null && sizes != null) {
                        widget.options.putParcelableArrayList(sizesKey, sizes);
                        sizes = null;
                    }
                    continue;
                }
                if (event != XmlPullParser.START_TAG) continue;
                switch (xml.getName()) {
                    case "grant" -> {
                        String pkg = xml.getAttributeValue(null, "pkg");
                        ApkPackage installed = mPm.get(pkg);
                        String owner = xml.getAttributeValue(null, "owner");
                        if (installed != null && installed.uid() == xml.getAttributeInt(null, "uid", -1)
                                && java.util.Objects.equals(owner, installed.enabledStateOwner())) {
                            mBindGrants.put(pkg, new GrantState(pkg, installed.uid(), owner));
                        }
                    }
                    case "host" -> {
                        String pkg = xml.getAttributeValue(null, "pkg");
                        int uid = xml.getAttributeInt(null, "uid", -1);
                        String owner = xml.getAttributeValue(null, "owner");
                        ApkPackage installed = mPm.get(pkg);
                        // UID tombstones can survive reinstall. Only the original
                        // installation's known consent and bindings may be restored.
                        hosts.add(installed != null && installed.uid() == uid
                                && java.util.Objects.equals(owner, installed.enabledStateOwner())
                                ? new Host(uid, pkg, xml.getAttributeInt(null, "id", 0), owner) : null);
                    }
                    case "provider" -> {
                        ComponentName component = ComponentName.unflattenFromString(
                                xml.getAttributeValue(null, "component"));
                        Provider provider = component == null ? null : mProviders.get(component);
                        String tag = xml.getAttributeValue(null, "infoTag");
                        if (provider != null && tag != null && java.util.Objects.equals(
                                xml.getAttributeValue(null, "owner"), provider.owner.enabledStateOwner())) {
                            AppWidgetProviderInfo info = parse(provider.receiver, tag);
                            if (info != null) {
                                provider.info = info;
                                provider.infoTag = tag;
                            }
                        }
                    }
                    case "widget" -> {
                        widget = null;
                        int index = xml.getAttributeInt(null, "host", -1);
                        Host host = index >= 0 && index < hosts.size() ? hosts.get(index) : null;
                        if (host == null) break;
                        Widget restored = new Widget(xml.getAttributeInt(null, "id", 0));
                        String component = xml.getAttributeValue(null, "provider");
                        if (component != null) {
                            ComponentName name = ComponentName.unflattenFromString(component);
                            Provider provider = name == null ? null : mProviders.get(name);
                            // The provider's app is gone or another app took its name: the
                            // widget is not restored, and the host hears it was removed.
                            if (provider == null
                                    || provider.uid != xml.getAttributeInt(null, "providerUid", -1)
                                    || !java.util.Objects.equals(xml.getAttributeValue(null, "providerOwner"),
                                            provider.owner.enabledStateOwner())) {
                                break;
                            }
                            restored.provider = provider;
                            provider.widgets.add(restored);
                        }
                        restored.configPending = xml.getAttributeBoolean(null, "configPending", false);
                        restored.host = host;
                        if (!mHosts.contains(host)) mHosts.add(host);
                        host.widgets.add(restored);
                        mWidgets.add(restored);
                        mNextId = Math.max(mNextId, restored.id);
                        widget = restored;
                    }
                    case "option" -> {
                        if (widget != null) readOption(widget.options, xml);
                    }
                    case "sizes" -> {
                        sizes = new ArrayList<>();
                        sizesKey = xml.getAttributeValue(null, "key");
                    }
                    case "size" -> {
                        if (sizes != null) {
                            sizes.add(new SizeF(xml.getAttributeFloat(null, "w", 0),
                                    xml.getAttributeFloat(null, "h", 0)));
                        }
                    }
                    default -> { }
                }
            }
            for (Host host : hosts) {
                if (host != null && !mHosts.contains(host)) mHosts.add(host);
            }
        } catch (FileNotFoundException none) {
            // A new device: no widgets yet.
        } catch (Exception failure) {
            SystemServer.log("appwidget: state not restored: " + failure);
            // What could be read is kept; the next save would replace the rest. Keep the
            // unreadable original beside it for the user or a later version.
            try {
                File base = mFile.getBaseFile();
                java.nio.file.Files.copy(base.toPath(), new File(base.getPath() + ".unreadable-"
                        + System.currentTimeMillis()).toPath());
            } catch (IOException | RuntimeException copy) {
                SystemServer.log("appwidget: unreadable state not kept: " + copy);
            }
        }
    }

    private static void readOption(Bundle options, TypedXmlPullParser xml) {
        String key = xml.getAttributeValue(null, "key");
        String type = xml.getAttributeValue(null, "type");
        String value = xml.getAttributeValue(null, "value");
        if (key == null || type == null || value == null) return;
        try {
            switch (type) {
                case "int" -> options.putInt(key, Integer.parseInt(value));
                case "long" -> options.putLong(key, Long.parseLong(value));
                case "boolean" -> options.putBoolean(key, Boolean.parseBoolean(value));
                case "float" -> options.putFloat(key, Float.parseFloat(value));
                case "string" -> options.putString(key, value);
                default -> { }
            }
        } catch (NumberFormatException ignored) {
            // A damaged value is dropped; the host reports sizes again as it lays out.
        }
    }

    // --- the production environment -----------------------------------------------------------

    /** Identity, broadcasts, activities and IntentSenders through the system server. */
    static final class Server implements Environment {
        private final ActivityManagerService mAm;
        private final ActivityTaskManagerService mAtm;
        private final PackageManagerService mPm;
        private final java.util.concurrent.ScheduledExecutorService mTimer =
                Executors.newSingleThreadScheduledExecutor(task -> {
                    Thread t = new Thread(task, "appwidget-updates");
                    t.setDaemon(true);
                    return t;
                });

        Server(ActivityManagerService am, ActivityTaskManagerService atm, PackageManagerService pm) {
            mAm = am;
            mAtm = atm;
            mPm = pm;
        }

        @Override public ApkPackage caller() {
            CallerIdentity callers = mAm.callers();
            if (callers.isSystem()) return null;
            String name = callers.callerPackage();
            ApkPackage code = callers.packageCodeForPid(callers.callerPid(), callers.callerUid());
            if (code == null || !code.packageName.equals(name)) {
                throw new SecurityException("Unrecognized application Binder identity");
            }
            return code;
        }

        @Override public boolean callerHolds(String permission) {
            return mPm.checkUidPermission(permission, Binder.getCallingUid())
                    == PackageManager.PERMISSION_GRANTED;
        }

        @Override public boolean foreground(int uid) {
            return mAm.callers().shortcutForeground(uid);
        }

        @Override public boolean canSee(String source, String target) {
            return mPm.canSeeInstalledPackage(source, target);
        }

        /** Called during the provider's own call: its process and uid are the caller's. */
        @Override public boolean canRead(Uri uri, int uid) {
            return mAm.checkContentUriPermissionFull(uri, Binder.getCallingPid(), uid,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION, 0) == PackageManager.PERMISSION_GRANTED;
        }

        @Override public void broadcast(Intent intent) {
            mAm.sendBroadcastFor("android", intent, null);
        }

        @Override public int startActivity(Intent intent) {
            return mAtm.startActivityForVerifiedCreator("android", intent, null, () -> true);
        }

        @Override public IntentSender activitySender(Intent intent) {
            android.content.IIntentSender sender = mAm.pendingIntents().get(
                    ActivityManager.INTENT_SENDER_ACTIVITY, "android", 0, new Intent[] {intent}, null,
                    android.app.PendingIntent.FLAG_ONE_SHOT | android.app.PendingIntent.FLAG_IMMUTABLE
                            | android.app.PendingIntent.FLAG_CANCEL_CURRENT);
            return sender == null ? null : new IntentSender(sender);
        }

        @Override public void send(IntentSender sender, Intent fillIn) {
            PendingIntents.Record record = mAm.pendingIntents().record(sender.getTarget());
            if (record == null) throw new IllegalArgumentException("Unknown IntentSender");
            mAm.pendingIntents().send(record, fillIn, null);
        }

        @Override public Runnable repeat(Runnable task, long periodMs) {
            java.util.concurrent.ScheduledFuture<?> future = mTimer.scheduleAtFixedRate(() -> {
                try {
                    task.run();
                } catch (RuntimeException failure) {
                    SystemServer.log("appwidget: periodic update failed: " + failure);
                }
            }, periodMs, periodMs, TimeUnit.MILLISECONDS);
            return () -> future.cancel(false);
        }
    }
}
