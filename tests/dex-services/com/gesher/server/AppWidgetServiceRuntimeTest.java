/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.app.ActivityManager;
import android.appwidget.AppWidgetManager;
import android.appwidget.AppWidgetProviderInfo;
import android.appwidget.PendingHostUpdate;
import android.content.ComponentName;
import android.content.IIntentReceiver;
import android.content.IIntentSender;
import android.content.Intent;
import android.content.IntentSender;
import android.content.pm.IPinItemRequest;
import android.content.pm.LauncherApps;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Parcel;
import android.os.RemoteException;
import android.util.SizeF;
import android.util.TypedValue;
import android.widget.RemoteViews;

import com.android.internal.appwidget.IAppWidgetHost;
import com.android.internal.appwidget.IAppWidgetService;

import java.io.File;
import java.lang.reflect.Field;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/**
 * AppWidgetService with the real APK parser, provider resources, package manager and
 * Binder marshalling (generated AIDL Proxy/Stub over a Parcel); only the caller's
 * identity, broadcasts, activity starts, IntentSenders and the periodic timer are
 * recorded instead of reaching other processes:
 *
 *   AppWidgetServiceRuntimeTest widgetapp.apk widgethost.apk gesher-widgets.apk lifecycle.apk
 */
public final class AppWidgetServiceRuntimeTest {
    static int checks;

    static void check(boolean value, String message) {
        checks++;
        if (!value) throw new AssertionError(message);
    }

    interface Work { void run() throws Exception; }

    static void rejects(Class<? extends Throwable> kind, Work work) {
        try {
            work.run();
        } catch (Throwable failure) {
            check(kind.isInstance(failure), "unexpected failure " + failure);
            return;
        }
        throw new AssertionError("missing " + kind.getSimpleName());
    }

    /** Force generated AIDL Proxy/Stub Parcel dispatch inside this fixture VM. */
    static IAppWidgetService wire(IBinder service) {
        return IAppWidgetService.Stub.asInterface(new Binder() {
            @Override public IInterface queryLocalInterface(String descriptor) { return null; }
            @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                    throws RemoteException { return service.transact(code, data, reply, flags); }
        });
    }

    static final class Sender extends IIntentSender.Stub {
        @Override public void send(int code, Intent intent, String resolvedType, IBinder allowlistToken,
                IIntentReceiver finishedReceiver, String requiredPermission, Bundle options) { }
    }

    /** The boundaries: who calls, and what would have reached other processes. */
    static final class Env implements AppWidgetService.Environment {
        volatile ApkPackage caller;
        final Set<String> held = Collections.synchronizedSet(new HashSet<>());
        volatile boolean foreground = true;
        volatile boolean visible = true;
        final List<Intent> broadcasts = Collections.synchronizedList(new ArrayList<>());
        final List<Intent> started = Collections.synchronizedList(new ArrayList<>());
        final List<Intent> senders = Collections.synchronizedList(new ArrayList<>());
        final List<Intent> sent = Collections.synchronizedList(new ArrayList<>());
        final List<Long> periods = Collections.synchronizedList(new ArrayList<>());
        final List<Runnable> periodic = Collections.synchronizedList(new ArrayList<>());
        int cancelled;

        @Override public ApkPackage caller() { return caller; }
        @Override public boolean callerHolds(String permission) { return held.contains(permission); }
        @Override public boolean foreground(int uid) { return foreground; }
        @Override public boolean canSee(String source, String target) { return visible; }
        @Override public boolean canRead(Uri uri, int uid) { return "com.gesher.widgetapp.files".equals(uri.getAuthority()); }
        @Override public void broadcast(Intent intent) { broadcasts.add(intent); }
        @Override public int startActivity(Intent intent) { started.add(intent); return ActivityManager.START_SUCCESS; }
        @Override public IntentSender activitySender(Intent intent) { senders.add(intent); return new IntentSender((IIntentSender) new Sender()); }
        @Override public void send(IntentSender sender, Intent fillIn) { sent.add(fillIn); }
        @Override public Runnable repeat(Runnable task, long periodMs) {
            periods.add(periodMs);
            periodic.add(task);
            return () -> { synchronized (this) { cancelled++; } };
        }

        Intent last(String action) {
            synchronized (broadcasts) {
                for (int i = broadcasts.size() - 1; i >= 0; i--) {
                    if (action.equals(broadcasts.get(i).getAction())) return broadcasts.get(i);
                }
            }
            return null;
        }

        int count(String action, ComponentName component) {
            int n = 0;
            synchronized (broadcasts) {
                for (Intent i : broadcasts) if (action.equals(i.getAction()) && component.equals(i.getComponent())) n++;
            }
            return n;
        }
    }

    /** What a host hears. */
    static class HostCallbacks extends IAppWidgetHost.Stub {
        final List<String> events = Collections.synchronizedList(new ArrayList<>());
        volatile RemoteViews lastViews;
        @Override public void updateAppWidget(int id, RemoteViews views) { lastViews = views; events.add("update " + id + (views == null ? " null" : "")); }
        @Override public void updateAppWidgetDeferred(int id) { events.add("deferred " + id); }
        @Override public void providerChanged(int id, AppWidgetProviderInfo info) { events.add("provider " + id); }
        @Override public void providersChanged() { events.add("providers"); }
        @Override public void viewDataChanged(int id, int viewId) { events.add("data " + id + " " + viewId); }
        @Override public void appWidgetRemoved(int id) { events.add("removed " + id); }
        boolean has(String event) { return events.contains(event); }
    }

    /** A host whose binder records its death links and can die. */
    static final class MortalHost extends HostCallbacks {
        final List<IBinder.DeathRecipient> linked = Collections.synchronizedList(new ArrayList<>());
        volatile int strayUnlinks;
        @Override public void linkToDeath(IBinder.DeathRecipient recipient, int flags) { linked.add(recipient); }
        @Override public boolean unlinkToDeath(IBinder.DeathRecipient recipient, int flags) {
            if (linked.remove(recipient)) return true;
            strayUnlinks++;
            return false;
        }
        int die() {
            List<IBinder.DeathRecipient> now = new ArrayList<>(linked);
            linked.clear();
            for (IBinder.DeathRecipient recipient : now) recipient.binderDied();
            return now.size();
        }
    }

    static Object field(Object target, Class<?> type, String name) throws Exception {
        Field f = type.getDeclaredField(name);
        f.setAccessible(true);
        return f.get(target);
    }

    static float dp(int complex) {
        check((complex & TypedValue.COMPLEX_UNIT_MASK) == TypedValue.COMPLEX_UNIT_DIP,
                "dimension is not raw dp: 0x" + Integer.toHexString(complex));
        return TypedValue.complexToFloat(complex);
    }

    /** A package's RemoteViews, as its process makes them (this VM is no app process). */
    static RemoteViews views(PackageManagerService pm, String packageName, int layout) {
        android.content.pm.ApplicationInfo app = pm.getApplicationInfo(packageName, 0, 0);
        return new RemoteViews(app, layout) { };
    }

    static AppWidgetProviderInfo find(List<AppWidgetProviderInfo> list, String className) {
        for (AppWidgetProviderInfo info : list) if (info.provider.getClassName().endsWith(className)) return info;
        return null;
    }

    static final class OwnerFixture {
        final PackageManagerService pm;
        final Env env = new Env();
        final AppWidgetService service;
        final IAppWidgetService api;
        OwnerFixture(PackageManagerService pm, ApkPackage builtin, File state) {
            this.pm = pm;
            service = new AppWidgetService(pm, env, state);
            service.trustBuiltInHost(builtin);
            api = wire(StandIn.of(IAppWidgetService.class, service).asBinder());
        }
        void caller(String name) { env.caller = pm.get(name); }
    }

    static File ownerState(File directory, String name, byte[] bytes) throws Exception {
        File file = new File(directory, name);
        for (String suffix : new String[] {"", ".bak", ".new"})
            java.nio.file.Files.deleteIfExists(new File(file.getPath() + suffix).toPath());
        if (bytes != null) java.nio.file.Files.write(file.toPath(), bytes);
        return file;
    }

    /** Remove provenance from a real saved state, preserving its actual IDs, options and UIDs. */
    static byte[] withoutOwners(byte[] state, String stripTag, boolean legacy) throws Exception {
        var input = android.util.Xml.resolvePullParser(new java.io.ByteArrayInputStream(state));
        var bytes = new java.io.ByteArrayOutputStream();
        var output = android.util.Xml.newSerializer();
        output.setOutput(bytes, "UTF-8");
        output.startDocument("UTF-8", true);
        for (int event = input.getEventType(); event != org.xmlpull.v1.XmlPullParser.END_DOCUMENT; event = input.next()) {
            if (event == org.xmlpull.v1.XmlPullParser.START_TAG) {
                output.startTag(null, input.getName());
                for (int i = 0; i < input.getAttributeCount(); i++) {
                    String name = input.getAttributeName(i);
                    if ((name.equals("owner") || name.equals("providerOwner"))
                            && (legacy || stripTag.equals("all") || stripTag.equals(input.getName()))) continue;
                    String value = legacy && name.equals("version") && input.getName().equals("gs")
                            ? "1" : input.getAttributeValue(i);
                    output.attribute(null, name, value);
                }
            } else if (event == org.xmlpull.v1.XmlPullParser.END_TAG) {
                output.endTag(null, input.getName());
            } else if (event == org.xmlpull.v1.XmlPullParser.TEXT) {
                output.text(input.getText());
            }
        }
        output.endDocument();
        return bytes.toByteArray();
    }

    static void installationOwners(String[] args, File directory) throws Exception {
        ApkPackage provider = ApkPackage.parse(args[0]), host = ApkPackage.parse(args[1]);
        ApkPackage builtin = ApkPackage.parse(args[2]);
        PackageManagerService pm = new PackageManagerService(List.of(provider, host, builtin), false);
        final String P = provider.packageName, H = host.packageName, B = builtin.packageName;
        final ComponentName counter = new ComponentName(P, P + ".CounterProvider");
        provider = pm.get(P); host = pm.get(H); builtin = pm.get(B);
        int providerUid = provider.uid(), hostUid = host.uid();
        String providerOwner = provider.enabledStateOwner(), hostOwner = host.enabledStateOwner();
        File state = ownerState(directory, "installation-owners.xml", null);
        OwnerFixture live = new OwnerFixture(pm, builtin, state);
        live.caller(B);
        live.api.setBindAppWidgetPermission(H, 0, true);
        live.caller(H);
        int id = live.api.allocateAppWidgetId(H, 301);
        check(live.api.bindAppWidgetId(H, id, 0, counter, null), "owner fixture initial consented bind");
        HostCallbacks callbacks = new HostCallbacks();
        live.api.startListening(callbacks, H, 301, new int[] {id});

        // A normal update changes the parsed code object but keeps installation identity.
        pm.add(ApkPackage.parse(args[0]));
        check(pm.get(P) != provider && pm.get(P).uid() == providerUid
                && providerOwner.equals(pm.get(P).enabledStateOwner()), "real provider update lost its installation owner");
        live.service.packageChanged(P);
        live.service.flush();
        check(callbacks.has("provider " + id) && counter.equals(live.api.getAppWidgetInfo(H, id).provider),
                "same-owner provider update lost its live widget");
        pm.add(ApkPackage.parse(args[1]));
        check(pm.get(H) != host && pm.get(H).uid() == hostUid
                && hostOwner.equals(pm.get(H).enabledStateOwner()), "real host update lost its installation owner");
        live.caller(H);
        live.service.packageChanged(H);
        check(java.util.Arrays.equals(live.api.getAppWidgetIdsForHost(H, 301), new int[] {id}),
                "same-owner host update lost its live IDs");
        live.service.flush();
        byte[] saved = java.nio.file.Files.readAllBytes(state.toPath());

        OwnerFixture restored = new OwnerFixture(pm, builtin, ownerState(directory, "owners-restored.xml", saved));
        restored.caller(H);
        check(java.util.Arrays.equals(restored.api.getAppWidgetIdsForHost(H, 301), new int[] {id})
                && counter.equals(restored.api.getAppWidgetInfo(H, id).provider), "same-owner updates did not restore binding");
        restored.caller(B);
        check(restored.api.hasBindAppWidgetPermission(H, 0), "same-owner update lost restored host consent");

        for (String missing : new String[] {"grant", "host", "widget", "all", "legacy"}) {
            boolean legacy = missing.equals("legacy");
            OwnerFixture unowned = new OwnerFixture(pm, builtin, ownerState(directory,
                    "owners-missing-" + missing + ".xml", withoutOwners(saved, missing, legacy)));
            unowned.caller(H);
            boolean bound = missing.equals("grant");
            check(unowned.api.getAppWidgetIdsForHost(H, 301).length == (bound ? 1 : 0)
                    && (unowned.api.getAppWidgetInfo(H, id) != null) == bound,
                    "missing " + missing + " provenance restored an unproven binding or lost an independently owned binding");
            unowned.caller(B);
            boolean granted = missing.equals("host") || missing.equals("widget");
            check(unowned.api.hasBindAppWidgetPermission(H, 0) == granted,
                    "missing " + missing + " provenance restored unproven consent or lost independent valid consent");
            if (!granted) {
                unowned.caller(H);
                int unconsented = unowned.api.allocateAppWidgetId(H, 301);
                check(unconsented > id && !unowned.api.bindAppWidgetId(H, unconsented, 0, counter, null),
                        "missing " + missing + " consent reused a prior ID or allowed a fresh unconsented bind");
                unowned.api.deleteAppWidgetId(H, unconsented);
                unowned.service.flush();
            }
        }

        // Deliberately withhold the asynchronous widget-removal callback: actual PM
        // uninstall/reinstall reuses its UID tombstone but creates another owner.
        pm.remove(H);
        pm.add(ApkPackage.parse(args[1]));
        check(pm.get(H).uid() == hostUid && !hostOwner.equals(pm.get(H).enabledStateOwner()),
                "host reinstall did not exercise actual reused UID and new owner");
        live.caller(H);
        check(live.api.getAppWidgetIdsForHost(H, 301).length == 0 && live.api.getAppWidgetInfo(H, id) == null,
                "same-UID host reinstall inherited live IDs before removal callback");
        live.caller(B);
        check(!live.api.hasBindAppWidgetPermission(H, 0), "same-UID host reinstall inherited live bind consent");
        OwnerFixture staleHost = new OwnerFixture(pm, builtin, ownerState(directory, "owners-stale-host.xml", saved));
        staleHost.caller(H);
        check(staleHost.api.getAppWidgetIdsForHost(H, 301).length == 0,
                "same-UID host reinstall inherited saved IDs");
        staleHost.caller(B);
        check(!staleHost.api.hasBindAppWidgetPermission(H, 0), "same-UID host reinstall inherited saved bind consent");

        // Real new consent and binding remain usable after the stale state is rejected.
        live.caller(B);
        live.api.setBindAppWidgetPermission(H, 0, true);
        live.caller(H);
        int fresh = live.api.allocateAppWidgetId(H, 301);
        check(fresh != id && live.api.bindAppWidgetId(H, fresh, 0, counter, null),
                "host reinstall could not bind with explicit new consent");
        live.service.flush();
        byte[] hostRebound = java.nio.file.Files.readAllBytes(state.toPath());
        pm.remove(P);
        pm.add(ApkPackage.parse(args[0]));
        check(pm.get(P).uid() == providerUid && !providerOwner.equals(pm.get(P).enabledStateOwner()),
                "provider reinstall did not exercise actual reused UID and new owner");
        int pending = live.api.allocateAppWidgetId(H, 301);
        boolean boundBeforeCallback = live.api.bindAppWidgetId(H, pending, 0, counter, null);
        AppWidgetProviderInfo pendingInfo = live.api.getAppWidgetInfo(H, pending);
        check(!boundBeforeCallback || pendingInfo != null && counter.equals(pendingInfo.provider),
                "bind reported success for a stale provider before its package-change callback");
        live.api.deleteAppWidgetId(H, pending);
        live.service.packageChanged(P);
        live.service.flush();
        check(live.api.getAppWidgetInfo(H, fresh) == null && live.api.getAppWidgetIdsForHost(H, 301).length == 0,
                "same-UID provider reinstall inherited live widget binding");
        OwnerFixture staleProvider = new OwnerFixture(pm, builtin,
                ownerState(directory, "owners-stale-provider.xml", hostRebound));
        staleProvider.caller(H);
        check(staleProvider.api.getAppWidgetIdsForHost(H, 301).length == 0
                && staleProvider.api.getAppWidgetInfo(H, fresh) == null, "same-UID provider reinstall inherited saved widget binding");
        staleProvider.caller(B);
        check(staleProvider.api.hasBindAppWidgetPermission(H, 0), "provider reinstall revoked the unchanged host's own consent");
        staleProvider.caller(H);
        int rebound = staleProvider.api.allocateAppWidgetId(H, 301);
        check(staleProvider.api.bindAppWidgetId(H, rebound, 0, counter, null),
                "reinstalled provider could not receive an explicit new binding");
        staleProvider.service.flush();
    }

    public static void main(String[] args) throws Exception {
        System.loadLibrary("android_runtime");
        android.content.res.AssetManager.createSystemAssetsInZygoteLocked(false,
                System.getenv("ANDROID_ROOT") + "/framework/framework-res.apk");
        var shared = Class.forName("com.android.internal.os.ApplicationSharedMemory");
        shared.getMethod("setInstance", shared).invoke(null, shared.getMethod("create").invoke(null));
        ApkPackage provider = ApkPackage.parse(args[0]);
        ApkPackage host = ApkPackage.parse(args[1]);
        ApkPackage builtin = ApkPackage.parse(args[2]);
        ApkPackage stranger = ApkPackage.parse(args[3]);
        PackageManagerService pm = new PackageManagerService(List.of(provider, host, builtin, stranger), false);
        provider = pm.get(provider.packageName);
        host = pm.get(host.packageName);
        builtin = pm.get(builtin.packageName);
        stranger = pm.get(stranger.packageName);
        check(builtin.packageName.equals(AppWidgetService.HOST_PACKAGE), "third APK is not Gesher Widgets");
        String P = provider.packageName, H = host.packageName, B = builtin.packageName, S = stranger.packageName;
        ComponentName counter = new ComponentName(P, P + ".CounterProvider");
        ComponentName configured = new ComponentName(P, P + ".ConfiguredProvider");
        ComponentName simple = new ComponentName(P, P + ".SimpleProvider");
        ComponentName configure = new ComponentName(P, P + ".ConfigureActivity");

        File dir = new File(System.getenv("ANDROID_DATA"), "appwidget-runtime-test");
        dir.mkdirs();
        File stateFile = new File(dir, "appwidgets.xml");
        stateFile.delete();
        new File(dir, "appwidgets.xml.bak").delete();
        Env env = new Env();
        AppWidgetService service = new AppWidgetService(pm, env, stateFile);
        IAppWidgetService api = wire(StandIn.of(IAppWidgetService.class, service).asBinder());

        // --- discovery, from the provider's own resources ---
        env.caller = host;
        List<AppWidgetProviderInfo> all = api.getInstalledProvidersForProfile(
                AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN, 0, null).getList();
        check(all.size() == 3, "providers: " + all);
        check(find(all, ".NotAProvider") == null, "a receiver without provider meta-data was listed");
        AppWidgetProviderInfo info = find(all, ".CounterProvider");
        check(info != null && dp(info.minWidth) == 180 && dp(info.minHeight) == 110
                && dp(info.minResizeWidth) == 110 && dp(info.minResizeHeight) == 40
                && dp(info.maxResizeWidth) == 400 && dp(info.maxResizeHeight) == 300,
                "CounterProvider dimensions");
        check(info.targetCellWidth == 3 && info.targetCellHeight == 2 && info.updatePeriodMillis == 60000
                && configure.equals(info.configure)
                && info.resizeMode == AppWidgetProviderInfo.RESIZE_BOTH
                && info.widgetCategory == AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN
                && info.widgetFeatures == (AppWidgetProviderInfo.WIDGET_FEATURE_RECONFIGURABLE
                        | AppWidgetProviderInfo.WIDGET_FEATURE_CONFIGURATION_OPTIONAL)
                && info.initialLayout != 0 && info.previewLayout == info.initialLayout
                && info.descriptionRes != 0 && "Counter".equals(info.label)
                && info.providerInfo != null && P.equals(info.providerInfo.packageName),
                "CounterProvider attributes: " + info);
        AppWidgetProviderInfo simpleInfo = find(all, ".SimpleProvider");
        check(simpleInfo.widgetCategory == (AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN
                | AppWidgetProviderInfo.WIDGET_CATEGORY_KEYGUARD) && simpleInfo.configure == null
                && simpleInfo.resizeMode == AppWidgetProviderInfo.RESIZE_NONE
                && dp(simpleInfo.minResizeWidth) == 40, "SimpleProvider attributes: " + simpleInfo);
        List<AppWidgetProviderInfo> keyguard = api.getInstalledProvidersForProfile(
                AppWidgetProviderInfo.WIDGET_CATEGORY_KEYGUARD, 0, null).getList();
        check(keyguard.size() == 1 && keyguard.get(0).provider.equals(simple), "category filter");
        check(api.getInstalledProvidersForProfile(-1, 0, S).getList().isEmpty(), "package filter");
        check(api.getInstalledProvidersForProfile(-1, 10, null) == null, "another profile");
        env.visible = false;
        check(api.getInstalledProvidersForProfile(-1, 0, null).getList().isEmpty(), "invisible providers listed");
        env.caller = provider;
        check(api.getInstalledProvidersForProfile(-1, 0, null).getList().size() == 3, "own providers hidden");
        env.visible = true;

        // --- allocation and the bind permission ---
        env.caller = host;
        int idA = api.allocateAppWidgetId(H, 7);
        check(idA > 0, "allocated " + idA);
        int[] ids = api.getAppWidgetIdsForHost(H, 7);
        check(ids.length == 1 && ids[0] == idA, "host ids");
        rejects(SecurityException.class, () -> api.allocateAppWidgetId(S, 7));
        check(!api.bindAppWidgetId(H, idA, 0, counter, null), "bound without the bind permission or consent");
        check(env.broadcasts.isEmpty(), "a refused bind sent broadcasts");
        rejects(SecurityException.class, () -> api.hasBindAppWidgetPermission(H, 0));
        rejects(SecurityException.class, () -> api.setBindAppWidgetPermission(H, 0, true));
        check(!api.isRequestPinAppWidgetSupported(), "pin supported without the device's host");

        // Gesher Widgets as the device installed it: a launcher's widget permissions.
        service.trustBuiltInHost(builtin);
        env.caller = builtin;
        check(!api.hasBindAppWidgetPermission(H, 0), "grant before consent");
        // Another APK under the host's name does not inherit the trust.
        ApkPackage replacement = ApkPackage.parse(args[2]);
        pm.add(replacement);
        env.caller = pm.get(B);
        rejects(SecurityException.class, () -> api.setBindAppWidgetPermission(H, 0, true));
        service.trustBuiltInHost(pm.get(B));
        builtin = pm.get(B);
        env.caller = builtin;
        api.setBindAppWidgetPermission(H, 0, true);
        check(api.hasBindAppWidgetPermission(H, 0), "consent not recorded");
        check(api.isRequestPinAppWidgetSupported(), "pin unsupported with the device's host");
        env.held.add(android.Manifest.permission.MODIFY_APPWIDGET_BIND_PERMISSIONS);
        env.caller = stranger;
        check(api.hasBindAppWidgetPermission(H, 0), "MODIFY_APPWIDGET_BIND_PERMISSIONS holder cannot read");
        env.held.clear();

        // Gesher Widgets' consent screen binds only the asking app's own widget id.
        env.caller = host;
        int idX = api.allocateAppWidgetId(H, 7);
        env.caller = builtin;
        check(!api.bindAppWidgetId(B, idX, 0, simple, null), "the device's host bound another app's widget unasked");
        Bundle wrongSubject = new Bundle();
        wrongSubject.putString(AppWidgetService.EXTRA_BIND_FOR, S);
        check(!api.bindAppWidgetId(B, idX, 0, simple, wrongSubject), "consent for one app bound another's widget");
        Bundle subject = new Bundle();
        subject.putString(AppWidgetService.EXTRA_BIND_FOR, H);
        check(api.bindAppWidgetId(B, idX, 0, simple, subject), "consented bind for the asking app refused");
        env.caller = host;
        check(!api.getAppWidgetOptions(H, idX).containsKey(AppWidgetService.EXTRA_BIND_FOR),
                "the consent subject was kept in the widget's options");
        api.deleteAppWidgetId(H, idX);
        service.flush();
        env.broadcasts.clear();

        // --- bind, broadcasts and periodic updates ---
        env.caller = host;
        Bundle options = new Bundle();
        options.putInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH, 120);
        check(api.bindAppWidgetId(H, idA, 0, counter, options), "consented bind refused");
        check(!api.bindAppWidgetId(H, idA, 0, simple, null), "rebound a bound widget");
        check(service.hasBoundWidgets(P) && !service.hasBoundWidgets(H), "bound widget packages");
        service.flush();
        check(env.count(AppWidgetManager.ACTION_APPWIDGET_ENABLED, counter) == 1, "no ENABLED");
        Intent update = env.last(AppWidgetManager.ACTION_APPWIDGET_UPDATE);
        check(update != null && counter.equals(update.getComponent())
                && java.util.Arrays.equals(update.getIntArrayExtra(AppWidgetManager.EXTRA_APPWIDGET_IDS), new int[] {idA}),
                "no UPDATE for the bound widget");
        check(env.periods.size() == 1 && env.periods.get(0) == AppWidgetService.MIN_UPDATE_PERIOD_MS,
                "updatePeriodMillis below 30 minutes not raised: " + env.periods);
        Bundle stored = api.getAppWidgetOptions(H, idA);
        check(stored.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH) == 120
                && stored.getInt(AppWidgetManager.OPTION_APPWIDGET_HOST_CATEGORY)
                        == AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN, "bind options");
        check(counter.equals(api.getAppWidgetInfo(H, idA).provider), "widget info");
        env.caller = provider;
        check(java.util.Arrays.equals(api.getAppWidgetIds(counter), new int[] {idA}), "provider ids");
        env.caller = stranger;
        rejects(SecurityException.class, () -> api.getAppWidgetIds(counter));
        check(api.getAppWidgetInfo(S, idA) == null, "a stranger reads the widget");
        env.periodic.get(0).run();
        service.flush();
        check(env.count(AppWidgetManager.ACTION_APPWIDGET_UPDATE, counter) == 2, "periodic UPDATE not sent");

        // --- views reach the listening host ---
        env.caller = host;
        HostCallbacks callbacks = new HostCallbacks();
        List<PendingHostUpdate> pending = api.startListening(callbacks, H, 7, new int[] {idA}).getList();
        check(pending.isEmpty(), "pending updates before any views: " + pending.size());
        env.caller = provider;
        RemoteViews views = views(pm, P, info.initialLayout);
        views.setTextViewText(0x7f0a0001, "hello");
        api.updateAppWidgetIds(P, new int[] {idA}, views);
        service.flush();
        check(callbacks.has("update " + idA) && callbacks.lastViews != null
                && P.equals(callbacks.lastViews.getPackage()), "update not delivered: " + callbacks.events);
        env.caller = stranger;
        api.updateAppWidgetIds(S, new int[] {idA}, views(pm, S, info.initialLayout));
        service.flush();
        check(callbacks.events.size() == 1, "a stranger updated the widget: " + callbacks.events);
        env.caller = provider;
        RemoteViews file = views(pm, P, info.initialLayout);
        // Not file://: RemoteViews canonicalizes it against storage this VM has no device for.
        file.setImageViewUri(0x7f0a0002, Uri.parse("https://example.invalid/image.png"));
        rejects(SecurityException.class, () -> api.updateAppWidgetIds(P, new int[] {idA}, file));
        RemoteViews foreign = views(pm, P, info.initialLayout);
        foreign.setImageViewUri(0x7f0a0002, Uri.parse("content://com.other.private/secret"));
        rejects(SecurityException.class, () -> api.updateAppWidgetIds(P, new int[] {idA}, foreign));
        RemoteViews own = views(pm, P, info.initialLayout);
        own.setImageViewUri(0x7f0a0002, Uri.parse("content://com.gesher.widgetapp.files/icon"));
        api.updateAppWidgetIds(P, new int[] {idA}, own);
        RemoteViews partial = views(pm, P, info.initialLayout);
        partial.setTextViewText(0x7f0a0001, "partial");
        api.partiallyUpdateAppWidgetIds(P, new int[] {idA}, partial);
        api.notifyAppWidgetViewDataChanged(P, new int[] {idA}, 0x7f0a0003);
        service.flush();
        check(callbacks.events.size() == 4 && callbacks.has("data " + idA + " " + 0x7f0a0003),
                "partial update and data change: " + callbacks.events);
        RemoteViews merged = api.getAppWidgetViews(P, idA);
        Parcel ownParcel = Parcel.obtain(), mergedParcel = Parcel.obtain();
        own.writeToParcel(ownParcel, 0);
        merged.writeToParcel(mergedParcel, 0);
        check(mergedParcel.dataSize() > ownParcel.dataSize(), "partial update not merged into the views");
        ownParcel.recycle();
        mergedParcel.recycle();

        // --- options from the host ---
        env.caller = host;
        Bundle sizes = new Bundle();
        sizes.putInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH, 238);
        sizes.putParcelableArrayList(AppWidgetManager.OPTION_APPWIDGET_SIZES,
                new ArrayList<>(List.of(new SizeF(238f, 138f))));
        api.updateAppWidgetOptions(H, idA, sizes);
        service.flush();
        Intent changed = env.last(AppWidgetManager.ACTION_APPWIDGET_OPTIONS_CHANGED);
        Bundle sent = changed == null ? null : changed.getBundleExtra(AppWidgetManager.EXTRA_APPWIDGET_OPTIONS);
        check(sent != null && changed.getIntExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, -1) == idA
                && sent.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH) == 238
                && sent.getInt(AppWidgetManager.OPTION_APPWIDGET_HOST_CATEGORY) != 0
                && List.of(new SizeF(238f, 138f)).equals(
                        sent.getParcelableArrayList(AppWidgetManager.OPTION_APPWIDGET_SIZES, SizeF.class)),
                "OPTIONS_CHANGED: " + sent);

        // --- what a host missed while not listening ---
        api.stopListening(H, 7);
        env.caller = provider;
        api.updateAppWidgetIds(P, new int[] {idA}, views);
        service.flush();
        check(callbacks.events.size() == 4, "a stopped host was called");
        env.caller = host;
        pending = api.startListening(callbacks, H, 7, new int[] {idA, 999999}).getList();
        check(pending.size() == 2, "pending updates: " + pending.size());
        Field type = PendingHostUpdate.class.getDeclaredField("type");
        type.setAccessible(true);
        Field id = PendingHostUpdate.class.getDeclaredField("appWidgetId");
        id.setAccessible(true);
        check((int) type.get(pending.get(0)) == 0 && (int) id.get(pending.get(0)) == idA
                && (int) type.get(pending.get(1)) == 3 && (int) id.get(pending.get(1)) == 999999,
                "a views update for the widget and removal of an unknown id");

        // --- one death link per listening host (the service is called directly, so the
        // host's own binder object receives the links) ---
        MortalHost mortal = new MortalHost();
        for (int round = 0; round < 3; round++) {
            service.startListening(mortal, H, 99, new int[0]);
            check(mortal.linked.size() == 1, "startListening linked " + mortal.linked.size() + " recipients");
            service.stopListening(H, 99);
            check(mortal.linked.isEmpty(), "stopListening left " + mortal.linked.size() + " death links");
        }
        service.startListening(mortal, H, 99, new int[0]);
        service.startListening(mortal, H, 99, new int[0]);
        check(mortal.linked.size() == 1, "listening again linked another recipient: " + mortal.linked.size());
        MortalHost successor = new MortalHost();
        service.startListening(successor, H, 99, new int[0]);
        check(mortal.linked.isEmpty() && successor.linked.size() == 1,
                "replaced callbacks are still watched: " + mortal.linked.size());
        check(successor.die() == 1, "host death ran more than one recipient");
        check(mortal.strayUnlinks == 0 && successor.strayUnlinks == 0, "a recipient was unlinked that was not linked");
        boolean stillListed = false;
        synchronized (field(service, AppWidgetService.class, "mLock")) {
            for (Object listed : (List<?>) field(service, AppWidgetService.class, "mHosts")) {
                stillListed |= ((AppWidgetService.Host) listed).hostId == 99;
            }
        }
        check(!stillListed, "a dead host without widgets stayed listening");
        service.stopListening(H, 99);

        // --- first configuration ---
        int idB = api.allocateAppWidgetId(H, 7);
        check(api.bindAppWidgetId(H, idB, 0, configured, null), "configured bind");
        check(api.isFirstConfigActivityPending(H, idB), "configuration not pending");
        rejects(IllegalArgumentException.class, () -> api.createAppWidgetConfigIntentSender(H, 424242, 0));
        IntentSender configSender = api.createAppWidgetConfigIntentSender(H, idB,
                Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_ACTIVITY_NEW_TASK);
        Intent configIntent = env.senders.get(env.senders.size() - 1);
        check(configSender != null && AppWidgetManager.ACTION_APPWIDGET_CONFIGURE.equals(configIntent.getAction())
                && configure.equals(configIntent.getComponent())
                && configIntent.getIntExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, -1) == idB
                && (configIntent.getFlags() & Intent.FLAG_GRANT_READ_URI_PERMISSION) == 0
                && (configIntent.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0, "configuration IntentSender");
        // The bind's own UPDATE is dispatched asynchronously: count after it went out.
        service.flush();
        int configuredUpdates = env.count(AppWidgetManager.ACTION_APPWIDGET_UPDATE, configured);
        check(configuredUpdates == 1, "configured bind sent " + configuredUpdates + " UPDATE broadcasts");
        service.activityEnded(new ComponentName(P, P + ".Other"), configIntent);
        service.flush();
        check(api.isFirstConfigActivityPending(H, idB), "another activity completed the configuration");
        service.activityEnded(configure, configIntent);
        service.flush();
        check(!api.isFirstConfigActivityPending(H, idB)
                && env.count(AppWidgetManager.ACTION_APPWIDGET_UPDATE, configured) == configuredUpdates + 1,
                "configuration end did not complete it");
        rejects(SecurityException.class, () -> api.setConfigActivityComplete(idB));

        // --- pinning, confirmed in Gesher Widgets ---
        env.caller = stranger;
        check(!api.requestPinAppWidget(S, counter, null, null), "pinned another app's widget");
        env.caller = provider;
        env.foreground = false;
        rejects(IllegalStateException.class, () -> api.requestPinAppWidget(P, counter, null, null));
        env.foreground = true;
        Bundle pinExtras = new Bundle();
        pinExtras.putString("fixture", "pin");
        IntentSender result = new IntentSender((IIntentSender) new Sender());
        check(api.requestPinAppWidget(P, counter, pinExtras, result), "pin request refused");
        Intent confirm = env.started.get(env.started.size() - 1);
        check(LauncherApps.ACTION_CONFIRM_PIN_APPWIDGET.equals(confirm.getAction())
                && new ComponentName(B, AppWidgetService.CONFIRM_PIN_ACTIVITY).equals(confirm.getComponent()),
                "pin confirmation: " + confirm);
        LauncherApps.PinItemRequest request = confirm.getParcelableExtra(LauncherApps.EXTRA_PIN_ITEM_REQUEST,
                LauncherApps.PinItemRequest.class);
        IPinItemRequest inner = (IPinItemRequest) field(request, LauncherApps.PinItemRequest.class, "mInner");
        check(request.getRequestType() == LauncherApps.PinItemRequest.REQUEST_TYPE_APPWIDGET
                && inner.isValid() && counter.equals(inner.getAppWidgetProviderInfo().provider)
                && "pin".equals(inner.getExtras().getString("fixture")), "pin request contents");
        env.caller = builtin;
        int idPin = api.allocateAppWidgetId(B, 1024);
        check(api.bindAppWidgetId(B, idPin, 0, counter, null), "the device's host could not bind");
        Bundle accept = new Bundle();
        accept.putInt(AppWidgetManager.EXTRA_APPWIDGET_ID, idA);
        check(!inner.accept(accept), "accepted another host's widget");
        env.caller = host;
        Bundle hostAccept = new Bundle();
        hostAccept.putInt(AppWidgetManager.EXTRA_APPWIDGET_ID, idPin);
        rejects(SecurityException.class, () -> inner.accept(hostAccept));
        env.caller = builtin;
        check(inner.accept(hostAccept) && !inner.isValid(), "pin not accepted");
        check(env.sent.size() == 1 && env.sent.get(0).getIntExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, -1) == idPin,
                "the app's result IntentSender did not get the widget id");
        check(!inner.accept(hostAccept), "a pin request accepted twice");

        // --- generated previews ---
        env.caller = provider;
        RemoteViews preview = views(pm, P, info.initialLayout);
        check(api.setWidgetPreview(counter, AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN, preview)
                && api.setWidgetPreview(counter, AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN, preview)
                && !api.setWidgetPreview(counter, AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN, preview),
                "preview rate limit");
        rejects(IllegalArgumentException.class, () -> api.setWidgetPreview(counter, 0, preview));
        env.caller = stranger;
        rejects(SecurityException.class, () -> api.setWidgetPreview(counter,
                AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN, preview));
        check(api.getWidgetPreview(S, counter, 0, AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN) == null,
                "a stranger read a preview");
        env.caller = host;
        check(api.getWidgetPreview(H, counter, 0, AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN) != null,
                "a consented host cannot read the preview");
        check(find(api.getInstalledProvidersForProfile(-1, 0, P).getList(), ".CounterProvider")
                .generatedPreviewCategories == AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN,
                "generated preview categories");
        env.caller = provider;
        api.removeWidgetPreview(counter, AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN);
        check(find(api.getInstalledProvidersForProfile(-1, 0, P).getList(), ".CounterProvider")
                .generatedPreviewCategories == 0, "preview not removed");

        // --- another definition of the provider ---
        int changesBefore = callbacks.events.size();
        api.updateAppWidgetProviderInfo(simple, "com.gesher.widgetapp.alternative");
        check(dp(find(api.getInstalledProvidersForProfile(-1, 0, P).getList(), ".SimpleProvider").minWidth) == 250,
                "alternative definition not used");
        rejects(IllegalArgumentException.class, () -> api.updateAppWidgetProviderInfo(simple, "missing.key"));
        env.caller = stranger;
        rejects(SecurityException.class, () -> api.updateAppWidgetProviderInfo(simple, null));
        service.flush();
        check(callbacks.events.size() > changesBefore && callbacks.has("providers"), "hosts not told providers changed");

        // --- restart: the device's state comes back ---
        service.flush();
        check(stateFile.isFile(), "state not saved");
        Env env2 = new Env();
        AppWidgetService restarted = new AppWidgetService(pm, env2, stateFile);
        restarted.trustBuiltInHost(builtin);
        IAppWidgetService api2 = wire(StandIn.of(IAppWidgetService.class, restarted).asBinder());
        env2.caller = host;
        int[] restored = api2.getAppWidgetIdsForHost(H, 7);
        check(restored.length == 2 && restored[0] == idA && restored[1] == idB, "host widgets not restored");
        Bundle restoredOptions = api2.getAppWidgetOptions(H, idA);
        check(restoredOptions.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH) == 238
                && List.of(new SizeF(238f, 138f)).equals(restoredOptions.getParcelableArrayList(
                        AppWidgetManager.OPTION_APPWIDGET_SIZES, SizeF.class)), "options not restored");
        check(!api2.isFirstConfigActivityPending(H, idB), "completed configuration restored as pending");
        check(api2.getAppWidgetViews(H, idA) == null, "views survived a restart");
        check(dp(find(api2.getInstalledProvidersForProfile(-1, 0, P).getList(), ".SimpleProvider").minWidth) == 250,
                "selected definition not restored");
        int next = api2.allocateAppWidgetId(H, 7);
        check(next > idPin, "widget ids reused after a restart: " + next);
        api2.deleteAppWidgetId(H, next);
        env2.caller = builtin;
        check(api2.hasBindAppWidgetPermission(H, 0), "bind consent not restored");
        check(java.util.Arrays.equals(api2.getAppWidgetIdsForHost(B, 1024), new int[] {idPin}), "pinned widget not restored");
        restarted.systemReady();
        restarted.flush();
        check(env2.count(AppWidgetManager.ACTION_APPWIDGET_ENABLED, counter) == 1
                && env2.count(AppWidgetManager.ACTION_APPWIDGET_UPDATE, counter) == 1
                && env2.count(AppWidgetManager.ACTION_APPWIDGET_UPDATE, configured) == 1
                && env2.count(AppWidgetManager.ACTION_APPWIDGET_ENABLED, simple) == 0
                && env2.periods.size() == 2, "device start broadcasts: " + env2.broadcasts + " " + env2.periods);

        // --- the provider's app is updated ---
        env2.caller = host;
        HostCallbacks callbacks2 = new HostCallbacks();
        api2.startListening(callbacks2, H, 7, new int[0]);
        pm.add(ApkPackage.parse(args[0]));
        restarted.packageChanged(P);
        restarted.flush();
        check(callbacks2.has("provider " + idA) && callbacks2.has("provider " + idB) && callbacks2.has("providers"),
                "hosts not told of the updated provider: " + callbacks2.events);
        check(env2.count(AppWidgetManager.ACTION_APPWIDGET_UPDATE, counter) == 2, "no UPDATE after the app update");

        // --- removal: DELETED, then DISABLED with the last widget ---
        api2.deleteAppWidgetId(H, idA);
        restarted.flush();
        Intent deleted = env2.last(AppWidgetManager.ACTION_APPWIDGET_DELETED);
        check(deleted != null && deleted.getIntExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, -1) == idA
                && env2.count(AppWidgetManager.ACTION_APPWIDGET_DISABLED, counter) == 0
                && !callbacks2.has("removed " + idA), "deleting one of two widgets (the host deleting its own id hears nothing back)");
        env2.caller = builtin;
        api2.deleteAppWidgetId(B, idPin);
        restarted.flush();
        check(env2.count(AppWidgetManager.ACTION_APPWIDGET_DISABLED, counter) == 1 && env2.cancelled >= 1,
                "the last widget's removal did not disable the provider");
        env2.caller = host;
        int widgetsBefore = api2.getAppWidgetIdsForHost(H, 7).length;
        restarted.packageRemoved(P);
        restarted.flush();
        check(widgetsBefore == 1 && api2.getAppWidgetIdsForHost(H, 7).length == 0
                && callbacks2.has("update " + idB + " null") && callbacks2.has("removed " + idB)
                && api2.getInstalledProvidersForProfile(-1, 0, null).getList().isEmpty(),
                "an uninstalled provider's widgets stayed");
        check(!restarted.hasBoundWidgets(P), "an uninstalled provider still counts as bound");
        restarted.packageRemoved(H);
        env2.caller = builtin;
        check(!api2.hasBindAppWidgetPermission(H, 0), "an uninstalled host kept its bind consent");
        rejects(UnsupportedOperationException.class,
                () -> api2.bindRemoteViewsService(H, idB, new Intent(), null, null, null, 0));

        // Installation provenance survives updates, never uninstall/reinstall or legacy state.
        installationOwners(args, dir);

        // --- the production registration ---
        IAppWidgetService registered = wire(Services.createInProcess(List.of())
                .get(android.content.Context.APPWIDGET_SERVICE));
        check(registered.getInstalledProvidersForProfile(-1, 0, null).getList().isEmpty()
                && registered.getMaxBitmapMemory() == AppWidgetService.maxBitmapMemory(),
                "registered appwidget service");
        check(PackageManagerService.FEATURES.containsKey(PackageManager.FEATURE_APP_WIDGETS),
                "App Widgets feature not declared");
        System.out.println("AppWidgetServiceRuntimeTest: " + checks + " checks passed");
    }
}
