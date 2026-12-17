/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.content.ComponentName;
import android.content.Intent;
import android.app.ActivityManager;
import android.net.Uri;
import android.os.Binder;
import android.os.RemoteException;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.IPackageManager;
import android.content.pm.InstallSourceInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ParceledListSlice;
import android.content.pm.ProviderInfo;
import android.content.pm.PermissionGroupInfo;
import android.content.pm.Signature;
import android.content.pm.SigningDetails;
import android.content.pm.ResolveInfo;
import android.content.pm.ServiceInfo;
import android.content.pm.VersionedPackage;

import com.android.internal.pm.pkg.component.ParsedComponent;

import java.util.ArrayList;
import java.util.Collection;
import java.util.EnumMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.function.Consumer;

/**
 * {@code package}: PackageManagerService, knowing the APKs it was given and the installed
 * packages ({@link Installer}; parsed with PackageParser2, {@link ApkPackage}). Each has its own UID in real microG mode. Packages come and go while it serves (install, uninstall): readers
 * see one version of the map, replaced as a whole.
 */
public final class PackageManagerService extends IPackageManager.Default {
    private volatile Map<String, ApkPackage> mPackages = new LinkedHashMap<>();
    // Candidate metadata only. Enabled state, removal, query flags and fresh Android
    // result objects remain the responsibility of each resolution under this monitor.
    private ProviderAuthorityIndex mProviderAuthorityIndex;
    private IntentPackageIndex mIntentPackageIndex;
    // Writes remain under this monitor; UID queries may borrow safely published metadata.
    private volatile VisibilitySnapshot mVisibilitySnapshot; // metadata, never decisions
    private PackageEnabledStore mEnabledStore; // guarded by this; snapshot reads are immutable
    private final boolean mTransientEnabled;
    private final boolean mCohost;
    private final PermissionPolicy mPermissions;
    /** Windows' mailto/tel/sms/geo handlers (WindowsUriHandlers), present only when registered. */
    private final WindowsUriHandlers mUriHandlers = new WindowsUriHandlers(WindowsHost::hasUrlHandler);
    private final Executor mPackageEventExecutor = Executors.newSingleThreadExecutor(task -> {
        Thread thread = new Thread(task, "gesher-package-events");
        thread.setDaemon(true);
        return thread;
    });
    private Consumer<Intent> mPackageEventSender = PackageManagerService::broadcastPackageEvent;
    private final List<Consumer<Intent>> mPackageEventListeners = new CopyOnWriteArrayList<>();
    private Consumer<ApkPackage> mEnabledStateKiller = this::restartEnabledPackage;
    private volatile Consumer<EnabledChange> mEnabledStateListener;
    private volatile Consumer<EnabledChange> mEnabledStateRestarter;

    /** Server-local lifecycle wiring: an app's PACKAGE_CHANGED extras confer no authority. */
    void setEnabledStateListener(Consumer<EnabledChange> listener, Consumer<EnabledChange> restarter) {
        mEnabledStateListener = listener;
        mEnabledStateRestarter = restarter;
    }
    private volatile Consumer<ApkPackage> mDesktopEnabledStateListener;

    /**
     * Updates the desktop shell's launcher's view after a package install or enabled-state
     * change, outside the package manager monitor.
     */
    void setDesktopEnabledStateListener(Consumer<ApkPackage> listener) {
        mDesktopEnabledStateListener = listener;
    }
    private void notifyDesktopLauncher(ApkPackage pkg) {
        Consumer<ApkPackage> desktop = mDesktopEnabledStateListener;
        if (desktop == null) return;
        try { desktop.accept(pkg); }
        catch (RuntimeException failure) {
            SystemServer.log("desktop launcher update failed: " + failure);
        }
    }

    private final List<Consumer<String>> mPackageRemoval = new ArrayList<>();
    private final List<Consumer<String>> mPackageRemovalChecks = new ArrayList<>();
    private volatile Consumer<Set<String>> mAccountRemovalReconciler = installed -> { };
    private volatile Map<String, ApkPackage> mRemoving = new LinkedHashMap<>();

    boolean isRemovalPending(String name) { return mRemoving.containsKey(name); }

    synchronized void beginPackageRemoval(ApkPackage original) {
        if (original == null || mPackages.get(original.packageName) != original
                || mRemoving.containsKey(original.packageName)) throw new SecurityException("Package removal already pending or changed");
        Map<String, ApkPackage> next = new LinkedHashMap<>(mRemoving);
        next.put(original.packageName, original);
        revokePackageResourceIndex(original.packageName);
        try { mRemoving = next; mVisibilitySnapshot = null; }
        finally { publishPackageResourceIndexes(); }
    }
    void endPackageRemoval(ApkPackage original) {
        boolean restored;
        synchronized (this) {
            if (mRemoving.get(original.packageName) != original) return;
            Map<String, ApkPackage> next = new LinkedHashMap<>(mRemoving);
            next.remove(original.packageName);
            try {
                mRemoving = next; mVisibilitySnapshot = null;
                restored = mPermissions.finishPackageRemoval(original);
            } finally { publishPackageResourceIndexes(); }
        }
        if (restored) mPermissions.packageRemovalRestored(original);
    }
    /** Installer holds its monitor and has restored every unresolved precommit journal. */
    void recoveredPackageRemovals() {
        List<ApkPackage> restored = new ArrayList<>();
        synchronized (this) {
            List<ApkPackage> previous = new ArrayList<>(mRemoving.values());
            try {
                mRemoving = new LinkedHashMap<>(); mVisibilitySnapshot = null;
                for (ApkPackage original : previous) {
                    if (mPermissions.finishPackageRemoval(original)) restored.add(original);
                }
            } finally { publishPackageResourceIndexes(); }
        }
        for (ApkPackage original : restored) mPermissions.packageRemovalRestored(original);
    }

    /** Server-local capability cleanup; never callable through the package Binder. */
    synchronized AutoCloseable onPackageRemoval(Consumer<String> cleanup) {
        mPackageRemoval.add(java.util.Objects.requireNonNull(cleanup));
        return () -> removePackageRemovalListener(cleanup);
    }
    synchronized void removePackageRemovalListener(Consumer<String> cleanup) { mPackageRemoval.remove(cleanup); }

    synchronized void onPackageRemovalCheck(Consumer<String> check) { mPackageRemovalChecks.add(check); }

    void checkPackageRemoval(String name) {
        List<Consumer<String>> checks;
        synchronized (this) { checks = new ArrayList<>(mPackageRemovalChecks); }
        for (Consumer<String> check : checks) check.accept(name);
    }

    /** Reconcile the account store against the Installer's authoritative registry. */
    void setAccountRemovalReconciler(Consumer<Set<String>> reconcile) {
        mAccountRemovalReconciler = reconcile;
    }

    void reconcileAccountRemovals(Set<String> installed) {
        mAccountRemovalReconciler.accept(installed);
    }

    void revokePackageCapabilities(String name) {
        ExternalStorageAccess.removePackage(this, name);
        List<Consumer<String>> cleanup;
        synchronized (this) { cleanup = new ArrayList<>(mPackageRemoval); }
        for (Consumer<String> action : cleanup) action.accept(name);
    }

    boolean hasTransientPackageState() { return mTransientEnabled; }
    private volatile AppOpsService mAppOps;
    private final java.util.concurrent.CopyOnWriteArrayList<Consumer<ApkPackage>> mPackageChanges =
            new java.util.concurrent.CopyOnWriteArrayList<>();

    public PermissionPolicy permissions() { return mPermissions; }

    private DeviceAdminPolicyService mDeviceAdminPolicy;
    synchronized DeviceAdminPolicyService deviceAdminPolicy() {
        if (mDeviceAdminPolicy == null) mDeviceAdminPolicy = new DeviceAdminPolicyService(this);
        return mDeviceAdminPolicy;
    }
    private DeviceAdminRequests mDeviceAdminRequests;
    synchronized DeviceAdminRequests deviceAdminRequests() {
        if (mDeviceAdminRequests == null) mDeviceAdminRequests = new DeviceAdminRequests(this);
        return mDeviceAdminRequests;
    }
    private ExactAlarmAccessRequests mExactAlarmAccessRequests;
    synchronized ExactAlarmAccessRequests exactAlarmAccessRequests() {
        if (mExactAlarmAccessRequests == null) mExactAlarmAccessRequests = new ExactAlarmAccessRequests(this);
        return mExactAlarmAccessRequests;
    }
    private volatile PowerAllowlist mPowerAllowlist;
    /** The user's battery optimization exemptions: durable, unless package state is transient. */
    PowerAllowlist powerAllowlist() {
        PowerAllowlist allowlist = mPowerAllowlist;
        if (allowlist != null) return allowlist;
        synchronized (this) {
            if (mPowerAllowlist == null) {
                mPowerAllowlist = new PowerAllowlist(this, mTransientEnabled ? null
                        : java.nio.file.Path.of(Device.dataDir(), "system", "power-allowlist"));
            }
            return mPowerAllowlist;
        }
    }

    /** One policy/operation ledger shared by the Binder and all server consumers. */
    public AppOpsService appOps() {
        AppOpsService service = mAppOps;
        if (service != null) return service;
        synchronized (this) {
            if (mAppOps == null) mAppOps = new AppOpsService(this, mTransientEnabled ? null
                    : new java.io.File(Device.dataDir(), "system/appops.xml"));
            return mAppOps;
        }
    }

    /** Runs after durable publication, outside the installer and package monitors. */
    public AutoCloseable onPackageChange(Consumer<ApkPackage> listener) {
        mPackageChanges.add(java.util.Objects.requireNonNull(listener));
        return () -> mPackageChanges.remove(listener);
    }

    /** Failure retirement must not inherit the caller's installer or PM monitor. */
    void storagePublicationFailed(ApkPackage pkg, java.util.function.BooleanSupplier stillFailed) {
        mPackageEventExecutor.execute(() -> {
            Services.Created services = Services.sLast;
            if (services != null && services.pm == this) {
                services.atm.killUidForPermissionChange(pkg, stillFailed);
            }
        });
    }


    @Override public String[] getSystemSharedLibraryNames() {
        try {
            return SharedLibraryRegistry.readSystem().names();
        } catch (java.io.IOException e) {
            throw new IllegalStateException("Cannot read system shared libraries", e);
        }
    }

    @Override public boolean isProtectedBroadcast(String action) {
        return mPermissions.isProtectedBroadcast(action);
    }

    private PackageInfo installedInfo(ApkPackage pkg, long flags) {
        PackageInfo info = mPermissions.annotate(pkg.packageInfo(flags));
        // The compatibility parser can collect an unverified signing block. In real
        // microG mode no public signature query may turn that block into trust.
        if (GmsSignatureSpoofing.isEnabled()
                && (flags & (PackageManager.GET_SIGNATURES | PackageManager.GET_SIGNING_CERTIFICATES)) != 0
                && !pkg.hasVerifiedSigningIdentity()) {
            info.signatures = null;
            info.signingInfo = null;
        }
        return info;
    }

    public PackageManagerService(Collection<ApkPackage> packages) {
        this(packages, true);
    }

    PackageManagerService(Collection<ApkPackage> packages, boolean persistentEnabled) {
        this(packages, persistentEnabled, false);
    }

    PackageManagerService(Collection<ApkPackage> packages, boolean persistentEnabled, boolean cohost) {
        mTransientEnabled = !persistentEnabled;
        mCohost = cohost;
        mPermissions = new PermissionPolicy(this, cohost);
        Map<String, ApkPackage> map = new LinkedHashMap<>();
        for (ApkPackage p : packages) {
            if (ContactsProviderSupport.hasBuiltInConflict(p)) {
                SystemServer.log("package " + p.packageName
                        + " skipped: claims a built-in contacts authority");
                continue;
            }
            if (map.put(p.packageName, p) != null) throw new IllegalArgumentException("Duplicate installed package");
        }
        if (cohost) {
            publishPackages(map);
            enabledStore();
        } else {
            try (PackageUids.Admission identity = PackageUids.prepare(map.values(), List.of())) {
                identity.commit();
                publishPackages(map);
                enabledStore();
                identity.accept();
            }
        }
        mPermissions.initializePackages();
    }

    boolean isCohost() { return mCohost; }

    private synchronized PackageEnabledStore enabledStore() {
        if (mEnabledStore == null) {
            java.nio.file.Path system = new java.io.File(Device.dataDir(), "system").toPath();
            PackageEnabledStore store = mTransientEnabled ? new PackageEnabledStore()
                    : new PackageEnabledStore(system.resolve("package-enabled-state").toFile(),
                            system.resolve("package-enabled-owners"));
            for (ApkPackage pkg : mPackages.values()) pkg.attachEnabledState(store, store.owner(pkg.packageName));
            mEnabledStore = store;
        }
        return mEnabledStore;
    }

    private static void checkBuiltInProviderOwner(ApkPackage pkg) {
        try {
            ContactsProviderSupport.checkPackageAdmission(pkg);
        } catch (android.content.pm.PackageParser.PackageParserException conflict) {
            throw new IllegalArgumentException(conflict.getMessage(), conflict);
        }
    }

    /** Finish owner I/O before an installer commits its durable package registry. */
    synchronized PackageUids.Admission prepareAdd(ApkPackage p) {
        checkBuiltInProviderOwner(p);
        PackageUids.Admission identity = PackageUids.prepare(List.of(p), mPackages.values());
        try {
            PackageEnabledStore store = enabledStore();
            if (!p.hasEnabledState(store)) p.attachEnabledState(store, store.owner(p.packageName));
            return identity;
        } catch (RuntimeException failure) {
            identity.close(); throw failure;
        }
    }

    /** Adds or replaces a package (an install or an update). */
    void add(ApkPackage p) { add(p, this); }

    synchronized void add(ApkPackage p, Object publicationLock) {
        try (PackageUids.Admission identity = prepareAdd(p)) {
            identity.commit();
            identity.accept();
            publishPrepared(p, publicationLock);
        }
    }

    /** Caller already committed the durable identity and package registry together. */
    void publishPrepared(ApkPackage p) { publishPrepared(p, this); }

    synchronized void publishPrepared(ApkPackage p, Object publicationLock) {
        if (p.uidPending() || p.uid() < 0) throw new IllegalStateException("Package identity was not admitted");
        Map<String, ApkPackage> map = new LinkedHashMap<>(mPackages);
        map.put(p.packageName, p);
        Runnable permissions = mPermissions.publishPackage(p, () -> {
            publishPackages(map);
            PackageManager.invalidatePackageInfoCache();
        }, publicationLock);
        mPackageEventExecutor.execute(() -> {
            synchronized (publicationLock) { }
            synchronized (PackageManagerService.this) { }
            long identity = Binder.clearCallingIdentity();
            try { permissions.run(); }
            finally { Binder.restoreCallingIdentity(identity); }
        });
    }

    /** Removes a package (an uninstall); returns it, or null. */
    synchronized ApkPackage remove(String packageName) {
        try (PackageUids.Admission identity = PackageUids.prepareRetire(mPackages.get(packageName))) {
            identity.commit();
            ApkPackage removed = removePrepared(packageName);
            identity.accept();
            return removed;
        }
    }

    synchronized ApkPackage removePrepared(String packageName) {
        Map<String, ApkPackage> map = new LinkedHashMap<>(mPackages);
        ApkPackage p = map.get(packageName);
        if (p != null) enabledStore().retire(packageName, p.enabledStateOwner());
        map.remove(packageName);
        publishPackages(map);
        if (p != null) {
            p.clearComponentStates();
            PackageManager.invalidatePackageInfoCache();
            ExternalStorageAccess.removePackage(this, packageName);
        }
        return p;
    }

    /** A completed durable publication, as distinct from boot scanning or an unchanged APK. */
    void packageInstalled(ApkPackage pkg, boolean replacing, Object publicationLock) {
        final String name = pkg.packageName;
        final int uid = pkg.uid();
        mPackageEventExecutor.execute(() -> {
            // A session also holds the installer monitor around its final consent/code
            // checks. Do not call application Binders until that outer lock is released.
            synchronized (publicationLock) { }
            if (get(name) != pkg || isRemovalPending(name)) return;
            // Verify the new record's App Links domains; until then it has no approval.
            DomainVerifications verifications = mDomainVerifications;
            if (verifications != null) verifications.packageChanged(name);
            notifyDesktopLauncher(pkg);
            for (Consumer<ApkPackage> listener : mPackageChanges) {
                if (get(name) != pkg || isRemovalPending(name)) return;
                listener.accept(pkg);
            }
            Intent added = new Intent(Intent.ACTION_PACKAGE_ADDED, Uri.fromParts("package", name, null))
                    .putExtra(Intent.EXTRA_UID, uid)
                    .putExtra(Intent.EXTRA_REPLACING, replacing);
            sendPackageEvent(added);
            if (replacing) {
                sendPackageEvent(new Intent(added).setAction(Intent.ACTION_PACKAGE_REPLACED));
                sendPackageEvent(new Intent(Intent.ACTION_MY_PACKAGE_REPLACED).setPackage(name));
            }
        });
    }

    /** Only after durable removal, with all old client capabilities revoked. */
    void packageRemoved(ApkPackage pkg, Object publicationLock) {
        final String name = pkg.packageName;
        final int uid = pkg.uid();
        mPackageEventExecutor.execute(() -> {
            synchronized (publicationLock) { }
            // Uninstalling revokes the package's domain verification and the user's choices.
            DomainVerifications verifications = mDomainVerifications;
            if (verifications != null) verifications.packageRemoved(name, pkg);
            Intent removed = new Intent(Intent.ACTION_PACKAGE_REMOVED, Uri.fromParts("package", name, null))
                    .putExtra(Intent.EXTRA_UID, uid).putExtra(Intent.EXTRA_REPLACING, false)
                    .putExtra(Intent.EXTRA_DATA_REMOVED, true);
            sendPackageEvent(removed);
            sendPackageEvent(new Intent(removed).setAction(Intent.ACTION_PACKAGE_FULLY_REMOVED));
            // PackageUids retains a tombstone for this name. No UID_REMOVED claim is made.
        });
    }

    private void sendPackageEvent(Intent intent) {
        // Server-local listeners observe committed events after the installer/PM locks
        // are released. An app cannot inject these callbacks by sending a broadcast.
        for (Consumer<Intent> listener : mPackageEventListeners) {
            try { listener.accept(new Intent(intent)); }
            catch (RuntimeException failure) {
                SystemServer.log("package listener failed: " + failure.getClass().getSimpleName());
            }
        }
        try { mPackageEventSender.accept(intent); }
        catch (RuntimeException failure) {
            SystemServer.log("package event unavailable: " + failure.getClass().getSimpleName());
        }
    }

    void onPackageEvent(Consumer<Intent> listener) { mPackageEventListeners.add(listener); }

    private static void broadcastPackageEvent(Intent intent) {
        long identity = Binder.clearCallingIdentity();
        try {
            ActivityManager.getService().broadcastIntentWithFeature(null, null, intent, null,
                    null, 0, null, null, null, null, null, -1, null, false, false, 0);
        } catch (RemoteException failure) {
            throw new IllegalStateException("Package event transport unavailable", failure);
        } finally { Binder.restoreCallingIdentity(identity); }
    }

    /** The packages, now. */
    Collection<ApkPackage> packages() {
        return mPackages.values();
    }

    /** The map is replaced as a whole; package metadata is admitted before publication. */
    Map<String, ApkPackage> packageSnapshot() { return mPackages; }

    /** Called under this monitor, or before the constructor publishes this service. */
    private void publishPackages(Map<String, ApkPackage> packages) {
        revokeChangedPackageResources(packages);
        try {
            mPackages = packages;
            // Retire references to removed/replaced code even if no provider or
            // permission query follows.
            mProviderAuthorityIndex = null;
            mIntentPackageIndex = null;
            mVisibilitySnapshot = null;
            mPermissions.invalidatePackageIndex();
        } finally { publishPackageResourceIndexes(); }
    }

    /** Candidates only; callers keep the publication monitor through actual matching. */
    private synchronized Collection<ApkPackage> intentPackages(Intent intent, ApkPackage.ComponentKind kind) {
        // Preserve the existing null-intent behavior in the family resolver.
        if (intent == null) return mPackages.values();
        ComponentName component = intent.getComponent();
        String packageName = intent.getPackage();
        if (component != null) {
            if (packageName != null && !packageName.equals(component.getPackageName())) return List.of();
            packageName = component.getPackageName();
        }
        if (packageName != null) {
            ApkPackage owner = mPackages.get(packageName);
            // Explicit components need no intent filters. Do not build an index
            // or inspect any unrelated package for either constrained query.
            return owner == null ? List.of() : List.of(owner);
        }
        Map<String, ApkPackage> packages = mPackages;
        IntentPackageIndex index = mIntentPackageIndex;
        if (index == null || index.packages != packages) {
            index = new IntentPackageIndex(packages);
            mIntentPackageIndex = index;
        }
        IntentCandidates candidates = index.families.computeIfAbsent(kind,
                family -> new IntentCandidates(packages, family));
        // IntentFilter.match skips action matching when the action is null.
        // Even a zero-action filter can then match its data/categories.
        return intent.getAction() == null ? candidates.withFilters
                : candidates.actions.getOrDefault(intent.getAction(), List.of());
    }

    /** Each family is built on first use, bounded by the installed declarations. */
    private static final class IntentPackageIndex {
        final Map<String, ApkPackage> packages;
        final Map<ApkPackage.ComponentKind, IntentCandidates> families =
                new EnumMap<>(ApkPackage.ComponentKind.class);
        IntentPackageIndex(Map<String, ApkPackage> packages) { this.packages = packages; }
    }

    private static final class IntentCandidates {
        final Map<String, List<ApkPackage>> actions;
        final List<ApkPackage> withFilters;

        IntentCandidates(Map<String, ApkPackage> packages, ApkPackage.ComponentKind kind) {
            Map<String, List<ApkPackage>> owners = new LinkedHashMap<>();
            List<ApkPackage> anyAction = new ArrayList<>();
            for (ApkPackage pkg : packages.values()) {
                List<? extends ParsedComponent> declarations = switch (kind) {
                    case ACTIVITY -> pkg.parsed.getActivities();
                    case SERVICE -> pkg.parsed.getServices();
                    case RECEIVER -> pkg.parsed.getReceivers();
                    case PROVIDER -> pkg.parsed.getProviders();
                };
                Set<String> seen = new java.util.HashSet<>();
                boolean hasFilters = false;
                for (ParsedComponent declaration : declarations) {
                    for (var info : declaration.getIntents()) {
                        hasFilters = true;
                        var filter = info.getIntentFilter();
                        for (int i = 0; i < filter.countActions(); i++) {
                            String action = filter.getAction(i);
                            if (seen.add(action)) owners.computeIfAbsent(action, key -> new ArrayList<>()).add(pkg);
                        }
                    }
                }
                if (hasFilters) anyAction.add(pkg);
            }
            owners.replaceAll((action, values) -> List.copyOf(values));
            actions = Map.copyOf(owners);
            withFilters = List.copyOf(anyAction);
        }
    }

    /** All possible owners in installed order; never cache a visibility decision. */
    synchronized List<ApkPackage> providerPackages(String authority) {
        if (authority == null) return List.of();
        Map<String, ApkPackage> packages = mPackages;
        ProviderAuthorityIndex index = mProviderAuthorityIndex;
        if (index == null || index.packages != packages) {
            index = new ProviderAuthorityIndex(packages);
            mProviderAuthorityIndex = index;
        }
        return index.owners.getOrDefault(authority, List.of());
    }

    /** Immutable, bounded by installed declarations, and tied to one package map. */
    private static final class ProviderAuthorityIndex {
        final Map<String, ApkPackage> packages;
        final Map<String, List<ApkPackage>> owners;

        ProviderAuthorityIndex(Map<String, ApkPackage> packages) {
            this.packages = packages;
            Map<String, List<ApkPackage>> candidates = new LinkedHashMap<>();
            for (ApkPackage pkg : packages.values()) {
                Set<String> components = new java.util.HashSet<>();
                Set<String> authorities = new java.util.HashSet<>();
                for (var provider : pkg.parsed.getProviders()) {
                    // ApkPackage.providers registers the first declaration before
                    // applying enabled/direct-boot flags; a duplicate adds no owner.
                    if (!components.add(provider.getName()) || provider.getAuthority() == null) continue;
                    for (String authority : provider.getAuthority().split(";")) {
                        if (authorities.add(authority)) {
                            candidates.computeIfAbsent(authority, key -> new ArrayList<>()).add(pkg);
                        }
                    }
                }
            }
            candidates.replaceAll((authority, values) -> List.copyOf(values));
            owners = Map.copyOf(candidates);
        }
    }

    public ApkPackage get(String packageName) {
        return packageName == null ? null : mPackages.get(packageName);
    }

    @Override
    public boolean isPackageAvailable(String packageName, int userId) {
        if (userId != 0) return false;
        if ("android".equals(packageName)) return true;
        return get(packageName) != null
                || BrowserPackageSupport.isBrowserPackage(packageName)
                || uriHandlerPackage(packageName);
    }

    WindowsUriHandlers uriHandlers() {
        return mUriHandlers;
    }

    /** The Windows URI handler package, while no APK of that name is installed and Windows has a handler. */
    private boolean uriHandlerPackage(String packageName) {
        return WindowsUriHandlers.isHandlerPackage(packageName) && get(packageName) == null
                && mUriHandlers.exists();
    }

    @Override
    public PackageInfo getPackageInfo(String packageName, long flags, int userId) {
        if (userId != 0) return null;
        if ("android".equals(packageName)) {
            PackageInfo info = new PackageInfo();
            info.packageName = "android";
            info.applicationInfo = platformApplication();
            info.setLongVersionCode(android.os.Build.VERSION.SDK_INT);
            if ((flags & PackageManager.GET_PROVIDERS) != 0
                    && ContactsProviderSupport.matchesProviderFlags(flags)) {
                info.providers = new ProviderInfo[] {
                        ContactsProviderSupport.contactsProviderInfo(),
                        ContactsProviderSupport.callLogProviderInfo()
                };
            }
            return info;
        }
        ApkPackage p = get(packageName);
        if (p != null) {
            return installedInfo(p, flags);
        }
        if (BrowserPackageSupport.isBrowserPackage(packageName)) {
            return BrowserPackageSupport.createPackageInfo(flags);
        }
        if (WindowsUriHandlers.isHandlerPackage(packageName)) {
            return mUriHandlers.packageInfo(flags);
        }
        return null;
    }

    @Override
    public PackageInfo getPackageInfoVersioned(VersionedPackage versionedPackage,
            long flags, int userId) {
        Objects.requireNonNull(versionedPackage);
        // AOSP uses the version to choose between static shared-library providers.
        // For ordinary packages (the single installed version Gesher publishes), it
        // resolves the package name exactly as the String overload does. Returning
        // Default's null makes ApplicationPackageManager throw NameNotFoundException
        // even when an application asks about its own installed package.
        return getPackageInfo(versionedPackage.getPackageName(), flags, userId);
    }

    @Override
    public String[] currentToCanonicalPackageNames(String[] names) {
        // There is no installed-package rename registry. Unknown and unchanged names
        // retain their positions, as they do on Android; the answer is not null.
        return names.clone();
    }

    @Override
    public String[] canonicalToCurrentPackageNames(String[] names) {
        return names.clone();
    }

    @Override
    public ApplicationInfo getApplicationInfo(String packageName, long flags, int userId) {
        if (userId != 0) return null;
        if ("android".equals(packageName)) return platformApplication();
        ApkPackage p = get(packageName);
        if (p != null) {
            return p.applicationInfo(flags);
        }
        if (BrowserPackageSupport.isBrowserPackage(packageName)) {
            return BrowserPackageSupport.createApplicationInfo(flags);
        }
        if (WindowsUriHandlers.isHandlerPackage(packageName)) {
            return mUriHandlers.applicationInfo(flags);
        }
        return null;
    }

    static ApplicationInfo platformApplication() {
        ApplicationInfo info = new ApplicationInfo();
        String root = System.getenv("ANDROID_ROOT");
        info.packageName = "android";
        info.sourceDir = (root == null ? "/system" : root) + "/framework/framework-res.apk";
        info.publicSourceDir = info.sourceDir;
        info.uid = android.os.Process.SYSTEM_UID;
        info.flags = ApplicationInfo.FLAG_SYSTEM | ApplicationInfo.FLAG_INSTALLED;
        info.enabled = true;
        info.targetSdkVersion = android.os.Build.VERSION.SDK_INT;
        return info;
    }

    @Override
    public int getTargetSdkVersion(String packageName) {
        ApkPackage p = get(packageName);
        return p == null ? -1 : p.parsed.getTargetSdkVersion();
    }

    @Override
    public ActivityInfo getActivityInfo(ComponentName className, long flags, int userId) {
        if (isRemovalPending(className.getPackageName())) return null;
        if (userId == 0 && PackageInstallerService.CONFIRM_ACTIVITY.equals(className)) {
            return mInstallerService.confirmationInfo();
        }
        if (userId == 0 && mInstallerService != null && PackageInstallerService.INSTALL_START.equals(className)) {
            return mInstallerService.installStartInfo();
        }
        ApkPackage p = get(className.getPackageName());
        if (p == null && userId == 0 && ExactAlarmAccessRequests.PACKAGE.equals(className.getPackageName())) {
            ActivityInfo nativeActivity = exactAlarmAccessRequests().activityInfo(className, flags);
            if (nativeActivity != null) return nativeActivity;
            nativeActivity = deviceAdminRequests().activityInfo(className, flags);
            if (nativeActivity != null) return nativeActivity;
        }
        if (p == null && BrowserPackageSupport.isBrowserPackage(className.getPackageName())) {
            return BrowserPackageSupport.activityInfo(className.getClassName(), flags);
        }
        if (p == null && userId == 0 && WindowsUriHandlers.isHandlerPackage(className.getPackageName())) {
            return mUriHandlers.activityInfo(className.getClassName(), flags);
        }
        return p == null ? null : p.activityInfo(className.getClassName(), flags);
    }

    @Override
    public ResolveInfo resolveIntent(Intent intent, String resolvedType, long flags,
            int userId) {
        List<ResolveInfo> all = query(intent, resolvedType, flags, userId);
        return all.isEmpty() ? null : all.get(0);
    }

    @Override
    public ParceledListSlice queryIntentActivities(Intent intent, String resolvedType,
            long flags, int userId) {
        return new ParceledListSlice<>(query(intent, resolvedType, flags, userId));
    }

    @Override
    public synchronized ParceledListSlice queryIntentActivityOptions(ComponentName caller, Intent[] specifics,
            String[] specificTypes, Intent intent, String resolvedType, long flags, int userId) {
        if (userId != 0) return new ParceledListSlice<>(new ArrayList<ResolveInfo>());
        Map<String, ApkPackage> packages;
        boolean hostBrowser;
        synchronized (this) {
            hostBrowser = !mPackages.containsKey(BrowserPackageSupport.PACKAGE);
            packages = new LinkedHashMap<>(mPackages);
            for (String removing : mRemoving.keySet()) packages.remove(removing);
        }
        return new ParceledListSlice<>(new ActivityOptionsResolver(packages, hostBrowser,
                exactAlarmAccessRequests(), deviceAdminRequests()).query(
                caller, specifics, specificTypes, intent, resolvedType, flags));
    }

    // A query spanning multiple records must not straddle an atomic enabled-state
    // batch. These readers do metadata/filter work only, never application callbacks.
    private synchronized List<ResolveInfo> query(Intent intent, String resolvedType, long flags, int userId) {
        if (userId == 0 && PackageInstallerService.isConfirmationIntent(intent)) {
            ResolveInfo confirmation = new ResolveInfo();
            confirmation.activityInfo = mInstallerService.confirmationInfo();
            confirmation.isDefault = true;
            return List.of(confirmation);
        }
        if (ExactAlarmAccessRequests.handles(intent, resolvedType) || DeviceAdminRequests.handles(intent, resolvedType)) {
            if (userId != 0) return new ArrayList<>();
            Map<String, ApkPackage> packages = new LinkedHashMap<>(mPackages);
            for (String removing : mRemoving.keySet()) packages.remove(removing);
            // Use the same AOSP filter cuts, system-priority normalization and ordering
            // as activity options. Installed iteration order must not select a handler.
            List<ResolveInfo> settings = new ActivityOptionsResolver(packages, false)
                    .activities(intent, resolvedType, flags);
            ResolveInfo nativeSettings = exactAlarmAccessRequests().resolve(intent, resolvedType, flags);
            if (nativeSettings != null) settings.add(nativeSettings);
            nativeSettings = deviceAdminRequests().resolve(intent, resolvedType, flags);
            if (nativeSettings != null) settings.add(nativeSettings);
            settings.sort(ActivityOptionsResolver.ORDER);
            return settings;
        }
        List<ResolveInfo> result = new ArrayList<>();
        for (ApkPackage p : intentPackages(intent, ApkPackage.ComponentKind.ACTIVITY)) {
            if (isRemovalPending(p.packageName)) continue;
            result.addAll(p.queryIntentActivities(intent, resolvedType, flags));
        }
        // Android's package installer for ACTION_INSTALL_PACKAGE / ACTION_VIEW of an APK
        // content URI (PackageInstallerService.startInstallIntent). As AOSP's InstallStart
        // (priority 1, third-party filter priorities clamped to 0) it comes first; an
        // installed app's own APK handler is still listed after it.
        if (userId == 0 && mInstallerService != null) {
            ResolveInfo installer = mInstallerService.resolveInstallStart(intent, resolvedType);
            if (installer != null) result.add(0, installer);
        }
        // The Windows default browser (BrowserPackageSupport), after the installed apps'
        // activities: an app's own http(s) filter still resolves first.
        if (intent != null && get(BrowserPackageSupport.PACKAGE) == null) {
            result.addAll(BrowserPackageSupport.queryIntentActivities(intent, resolvedType,
                    flags));
        }
        // Windows' mailto/tel/sms/geo handlers (WindowsUriHandlers), likewise after the
        // installed apps, and only while Windows has a handler registered for the scheme.
        if (intent != null && userId == 0 && get(WindowsUriHandlers.PACKAGE) == null) {
            result.addAll(mUriHandlers.queryIntentActivities(intent, resolvedType, flags));
        }
        // Verified App Links (docs/app-links.md): an implicit http(s) link goes to the apps
        // approved for its host, otherwise to the browsers, as on Android 12+.
        if (intent != null && userId == 0 && intent.getPackage() == null
                && intent.getComponent() == null && intent.hasWebURI()) {
            return AppLinkDomains.filter(intent, flags, result, mDomainVerifications);
        }
        return result;
    }

    private volatile DomainVerifications mDomainVerifications;

    /** Domain verification state and its verifier (docs/app-links.md), created on first use. */
    DomainVerifications domainVerifications() {
        DomainVerifications verifications = mDomainVerifications;
        if (verifications != null) return verifications;
        synchronized (this) {
            if (mDomainVerifications == null) {
                mDomainVerifications = new DomainVerifications(AppLinkDomains.packages(this),
                        new AppLinkVerifier(), mTransientEnabled ? null
                                : new java.io.File(Device.dataDir(), "system/domain-verification"),
                        DomainVerifications.daemonScheduler());
            }
            return mDomainVerifications;
        }
    }

    /** Visibility to an installed service, from the already authenticated caller's package. */
    synchronized boolean canSeeInstalledPackage(String source, String target) {
        PackageVisibility visibility = packageVisibility(false);
        ApkPackage caller = visibility.apk(source);
        if (caller == null) return false;
        // Package admission assigns isolated or authenticated shared identities
        // in both signature-spoofing modes.
        return visibility.canSee(caller.uid(), target);
    }

    /** The services {@code intent} resolves to, in every package. */
    synchronized List<ResolveInfo> services(Intent intent, String resolvedType, long flags) {
        List<ResolveInfo> result = new ArrayList<>();
        for (ApkPackage p : intentPackages(intent, ApkPackage.ComponentKind.SERVICE)) {
            if (isRemovalPending(p.packageName)) continue;
            result.addAll(p.queryIntentServices(intent, resolvedType, flags));
        }
        return result;
    }

    /** The manifest receivers {@code intent} reaches, in every package. */
    synchronized List<ResolveInfo> receivers(Intent intent, String resolvedType, long flags) {
        List<ResolveInfo> result = new ArrayList<>();
        for (ApkPackage p : intentPackages(intent, ApkPackage.ComponentKind.RECEIVER)) {
            if (isRemovalPending(p.packageName)) continue;
            result.addAll(p.queryIntentReceivers(intent, resolvedType, flags));
        }
        return result;
    }

    /** The provider with authority {@code authority} (one of its authorities), or null. */
    synchronized ProviderInfo provider(String authority, long flags) {
        for (ApkPackage p : providerPackages(authority)) {
            if (isRemovalPending(p.packageName)) continue;
            ProviderInfo info = p.providerForAuthority(authority, flags);
            if (info != null) return info;
        }
        return null;
    }

    @Override
    public ResolveInfo resolveService(Intent intent, String resolvedType, long flags,
            int userId) {
        List<ResolveInfo> all = services(intent, resolvedType, flags);
        return all.isEmpty() ? null : all.get(0);
    }

    @Override
    public ParceledListSlice queryIntentServices(Intent intent, String resolvedType,
            long flags, int userId) {
        return new ParceledListSlice<>(services(intent, resolvedType, flags));
    }

    @Override
    public ParceledListSlice queryIntentReceivers(Intent intent, String resolvedType,
            long flags, int userId) {
        return new ParceledListSlice<>(receivers(intent, resolvedType, flags));
    }

    /** No mainline (APEX/module) packages: Gesher's framework is not updated by modules. */
    @Override
    public List<android.content.pm.ModuleInfo> getInstalledModules(int flags) {
        return new ArrayList<>();
    }

    /** Usage hints for dexopt scheduling; Gesher compiles on install, not by use. */
    @Override
    public void notifyPackageUse(String packageName, int reason) {
    }

    @Override
    public synchronized ParceledListSlice queryIntentContentProviders(Intent intent, String resolvedType,
            long flags, int userId) {
        List<ResolveInfo> result = new ArrayList<>();
        if (intent == null || userId != 0) return new ParceledListSlice<>(result);
        for (ApkPackage p : intentPackages(intent, ApkPackage.ComponentKind.PROVIDER)) {
            if (isRemovalPending(p.packageName)) continue;
            result.addAll(p.queryIntentContentProviders(intent, resolvedType, flags));
        }
        if (android.provider.DocumentsContract.PROVIDER_INTERFACE.equals(intent.getAction())
                && (intent.getPackage() == null || "android".equals(intent.getPackage()))
                && intent.getComponent() == null) {
            ProviderInfo docProvider = hostedProvider(DocumentsStorageProvider.AUTHORITY, flags);
            if (docProvider != null) {
                ResolveInfo info = new ResolveInfo();
                info.providerInfo = docProvider;
                result.add(info);
            }
        }
        return new ParceledListSlice<>(result);
    }

    @Override
    public ServiceInfo getServiceInfo(ComponentName className, long flags, int userId) {
        if (isRemovalPending(className.getPackageName())) return null;
        ApkPackage p = get(className.getPackageName());
        return p == null ? null : p.serviceInfo(className.getClassName(), flags);
    }

    @Override
    public ActivityInfo getReceiverInfo(ComponentName className, long flags, int userId) {
        if (isRemovalPending(className.getPackageName())) return null;
        ApkPackage p = get(className.getPackageName());
        return p == null ? null : p.receiverInfo(className.getClassName(), flags);
    }

    @Override
    public ProviderInfo resolveContentProvider(String name, long flags, int userId) {
        if (userId != 0) return null;
        ProviderInfo hosted = hostedProvider(name, flags);
        if (hosted != null) return hosted;
        if (mHostedProviders == null && ContactsProviderSupport.isSystemAuthority(name)
                && ContentProviders.declaredProvider(this, name) == null) {
            ProviderInfo builtIn = ContactsProviderSupport.providerForAuthority(name, flags);
            if (builtIn != null) return builtIn;
        }
        return provider(name, flags);
    }

    private volatile ContentProviders mHostedProviders;

    void setHostedProviders(ContentProviders providers) { mHostedProviders = providers; }

    private ProviderInfo hostedProvider(String authority, long flags) {
        ContentProviders providers = mHostedProviders;
        ContentProviders.RegisteredProvider registration = providers == null ? null
                : providers.registeredProvider(authority);
        if (registration == null) return null;
        if (ContentProviders.declaredProvider(this, authority) != null) {
            throw new SecurityException("Conflicting hosted provider authority");
        }
        // With no explicit Direct Boot flags, both classes are available to the unlocked user.
        long bootFlags = flags & (PackageManager.MATCH_DIRECT_BOOT_AWARE
                | PackageManager.MATCH_DIRECT_BOOT_UNAWARE);
        long awareness = registration.info.directBootAware ? PackageManager.MATCH_DIRECT_BOOT_AWARE
                : PackageManager.MATCH_DIRECT_BOOT_UNAWARE;
        if (bootFlags != 0 && (bootFlags & awareness) == 0) return null;
        return new ProviderInfo(registration.info);
    }

    @Override
    public ProviderInfo getProviderInfo(ComponentName className, long flags, int userId) {
        if (userId != 0 || className == null) return null;
        if (ContactsProviderSupport.PACKAGE.equals(className.getPackageName())) {
            return ContactsProviderSupport.providerForComponent(className.getClassName(), flags);
        }
        if (isRemovalPending(className.getPackageName())) return null;
        ApkPackage p = get(className.getPackageName());
        if (p == null) return null;
        for (ProviderInfo info : p.providers(flags)) {
            if (info.name.equals(className.getClassName())) return info;
        }
        return null;
    }

    @Override
    public synchronized ParceledListSlice getInstalledPackages(long flags, int userId) {
        List<PackageInfo> result = new ArrayList<>();
        for (ApkPackage p : mPackages.values()) {
            result.add(installedInfo(p, flags));
        }
        return new ParceledListSlice<>(result);
    }

    @Override
    public synchronized ParceledListSlice<PackageInfo> getPackagesHoldingPermissions(String[] permissions,
            long flags, int userId) {
        Objects.requireNonNull(permissions);
        List<PackageInfo> result = new ArrayList<>();
        if (userId != 0) return new ParceledListSlice<>(result);
        for (ApkPackage pkg : mPackages.values()) {
            if (isRemovalPending(pkg.packageName)) continue;
            if ((flags & PackageManager.MATCH_SYSTEM_ONLY) != 0 && !pkg.isSystemAddon()) continue;
            List<String> held = new ArrayList<>();
            for (String permission : permissions) {
                if (mPermissions.granted(permission, pkg.packageName)) held.add(permission);
            }
            if (held.isEmpty()) continue;
            PackageInfo info = installedInfo(pkg, flags);
            // Without GET_PERMISSIONS Android returns only the matching requested
            // names, preserving the query's order/duplicates. With it, keep the full
            // manifest permission inventory and the current grant flags instead.
            if ((flags & PackageManager.GET_PERMISSIONS) == 0) {
                info.requestedPermissions = held.toArray(new String[0]);
            }
            result.add(info);
        }
        return new ParceledListSlice<>(result);
    }

    @Override
    public synchronized ParceledListSlice getInstalledApplications(long flags, int userId) {
        List<ApplicationInfo> result = new ArrayList<>();
        for (ApkPackage p : mPackages.values()) {
            result.add(p.applicationInfo(flags));
        }
        return new ParceledListSlice<>(result);
    }

    /** Installed overrides survive restart/update and retire with the installation. */
    @Override
    public int getComponentEnabledSetting(ComponentName componentName, int userId) {
        // ComputerEngine checks cross-user access before looking up a component's
        // user; a privileged lookup of a nonexistent user reports DISABLED.
        enforceCrossUser(userId);
        if (componentName == null) return PackageManager.COMPONENT_ENABLED_STATE_DEFAULT;
        if (userId != 0) return PackageManager.COMPONENT_ENABLED_STATE_DISABLED;
        String pkg = componentName.getPackageName();
        ApkPackage installed = get(pkg);
        if (installed != null) return installed.componentEnabledState(componentName.getClassName());
        // As Settings.getComponentEnabledSettingLPr: an unknown package throws, an unknown
        // class of a known package is DEFAULT. Gesher's browser and available Windows
        // URI handler packages keep their host component state.
        if (get(pkg) == null && !BrowserPackageSupport.isBrowserPackage(pkg)
                && !uriHandlerPackage(pkg)) {
            throw new IllegalArgumentException("Unknown package: " + pkg);
        }
        return PackageManager.COMPONENT_ENABLED_STATE_DEFAULT;
    }

    @Override
    public void setComponentEnabledSetting(ComponentName componentName, int newState, int flags,
            int userId, String callingPackage) {
        if (userId != 0) return;
        setComponentEnabledSettings(List.of(new PackageManager.ComponentEnabledSetting(
                componentName, newState, flags)), userId, callingPackage);
    }

    @Override
    public void setApplicationEnabledSetting(String packageName, int newState, int flags,
            int userId, String callingPackage) {
        if (userId != 0) return;
        setComponentEnabledSettings(List.of(new PackageManager.ComponentEnabledSetting(
                packageName, newState, flags)), userId, callingPackage);
    }

    @Override
    public synchronized void setComponentEnabledSettings(
            List<PackageManager.ComponentEnabledSetting> settings, int userId,
            String callingPackage) {
        // AOSP returns for a nonexistent user before validating caller-owned input.
        if (userId != 0) return;
        if (settings == null) throw new IllegalArgumentException("settings is null");
        if (settings.isEmpty()) throw new IllegalArgumentException("settings is empty");
        enforceCrossUser(userId);
        // Capture caller-owned input, then validate the entire batch before any state,
        // persistence, cache, process or broadcast change.
        List<PackageManager.ComponentEnabledSetting> captured = new ArrayList<>(settings);
        java.util.Set<ComponentName> components = new java.util.HashSet<>();
        java.util.Set<String> applications = new java.util.HashSet<>();
        Map<String, Integer> componentFlags = new LinkedHashMap<>();
        for (PackageManager.ComponentEnabledSetting setting : captured) {
            if (setting == null) throw new IllegalArgumentException("null enabled setting");
            checkEnabledState(setting.getEnabledState());
            String name = setting.getPackageName();
            checkEnabledPackage(name);
            if (setting.isComponent()) {
                ComponentName component = setting.getComponentName();
                if (!components.add(component)) throw new IllegalArgumentException("Duplicate component: " + component);
                Integer previous = componentFlags.putIfAbsent(name, setting.getEnabledFlags());
                if (previous != null && ((previous ^ setting.getEnabledFlags()) & PackageManager.DONT_KILL_APP) != 0) {
                    throw new IllegalArgumentException("Conflicting DONT_KILL_APP flags for " + name);
                }
                if (!hasComponent(component)) throw new IllegalArgumentException("Component class "
                        + component.getClassName() + " does not exist in " + name);
            } else if (!applications.add(name)) {
                throw new IllegalArgumentException("Duplicate package: " + name);
            }
        }
        PackageEnabledStore store = enabledStore();
        Map<String, PackageEnabledStore.Entry> changed = new LinkedHashMap<>();
        Map<String, EnabledChange> events = new LinkedHashMap<>();
        for (PackageManager.ComponentEnabledSetting setting : captured) {
            ApkPackage pkg = get(setting.getPackageName());
            int state = setting.getEnabledState();
            if (setting.isComponent() && state > PackageManager.COMPONENT_ENABLED_STATE_DISABLED) {
                // Android accepts the enum but ignores application-only states for components.
                continue;
            }
            PackageEnabledStore.Entry accumulated = changed.get(pkg.packageName);
            PackageEnabledStore.State before = accumulated == null ? pkg.enabledState() : accumulated.state();
            PackageEnabledStore.State after = setting.isComponent()
                    ? before.component(setting.getClassName(), state) : before.application(state);
            if (before.equals(after)) continue;
            changed.put(pkg.packageName, new PackageEnabledStore.Entry(pkg.enabledStateOwner(), after));
            EnabledChange event = events.computeIfAbsent(pkg.packageName, ignored -> new EnabledChange(pkg));
            event.components.add(setting.isComponent() ? setting.getClassName() : pkg.packageName);
            event.dontKill &= (setting.getEnabledFlags() & PackageManager.DONT_KILL_APP) != 0;
        }
        if (changed.isEmpty()) return;
        // Synchronous durability is also used for flags=0. SYNCHRONOUS therefore never
        // returns early, and a failed write publishes neither state nor side effects.
        store.commit(changed);
        for (EnabledChange event : events.values()) {
            if (!event.dontKill) event.pkg.retireEnabledProcesses();
        }
        PackageManager.invalidatePackageInfoCache();
        mPackageEventExecutor.execute(() -> {
            synchronized (PackageManagerService.this) { } // never call app code under PM's monitor
            for (EnabledChange event : events.values()) {
                Consumer<EnabledChange> listener = mEnabledStateListener;
                if (listener != null && event.current(this)) listener.accept(event);
                if (event.current(this)) notifyDesktopLauncher(event.pkg);
                if (!event.dontKill && event.restartCurrent(this)) {
                    try {
                        Consumer<EnabledChange> restarter = mEnabledStateRestarter;
                        if (restarter != null) restarter.accept(event);
                        else mEnabledStateKiller.accept(event.pkg);
                    }
                    catch (RuntimeException failure) {
                        SystemServer.log("enabled-state process restart unavailable: " + failure.getClass().getSimpleName());
                    }
                }
                Intent intent = new Intent(Intent.ACTION_PACKAGE_CHANGED,
                        Uri.fromParts("package", event.pkg.packageName, null))
                        .putExtra(Intent.EXTRA_UID, event.pkg.uid())
                        .putExtra(Intent.EXTRA_CHANGED_COMPONENT_NAME, event.components.get(0))
                        .putExtra(Intent.EXTRA_CHANGED_COMPONENT_NAME_LIST, event.components.toArray(new String[0]))
                        .putExtra(Intent.EXTRA_DONT_KILL_APP, event.dontKill);
                if (!event.components.contains(event.pkg.packageName)) {
                    intent.addFlags(Intent.FLAG_RECEIVER_REGISTERED_ONLY);
                }
                sendPackageEvent(intent);
            }
        });
    }

    static final class EnabledChange {
        final ApkPackage pkg;
        final List<String> components = new ArrayList<>();
        boolean dontKill = true;
        EnabledChange(ApkPackage pkg) { this.pkg = pkg; }

        boolean current(PackageManagerService pm) {
            return pm.get(pkg.packageName) == pkg && !pm.isRemovalPending(pkg.packageName);
        }
        boolean disablesApplication(PackageManagerService pm) {
            if (!current(pm) || !components.contains(pkg.packageName)) return false;
            int enabled = pkg.enabledState().application();
            return enabled != PackageManager.COMPONENT_ENABLED_STATE_ENABLED
                    && enabled != PackageManager.COMPONENT_ENABLED_STATE_DEFAULT;
        }
        boolean disables(PackageManagerService pm, ApkPackage owner, String component, ApkPackage.ComponentKind kind) {
            if (owner != pkg || !current(pm)) return false;
            if (disablesApplication(pm)) return true;
            int enabled = pkg.enabledState().component(component);
            return components.contains(component) && enabled != PackageManager.COMPONENT_ENABLED_STATE_ENABLED
                    && enabled != PackageManager.COMPONENT_ENABLED_STATE_DEFAULT;
        }
        boolean restartCurrent(PackageManagerService pm) {
            // Android's immediate non-KEEP package-change dispatch does not retract
            // its restart when a later KEEP call changes the setting. ATM captures
            // the affected process generation so this event cannot kill a new one.
            return current(pm);
        }
    }

    private void restartEnabledPackage(ApkPackage pkg) {
        Services.Created services = Services.sLast;
        if (services != null && services.pm == this) services.atm.restartForEnabledState(pkg);
    }

    private void enforceCrossUser(int userId) {
        if (userId < 0) throw new IllegalArgumentException("Invalid userId " + userId);
        int callingUid = Binder.getCallingUid();
        if (android.os.UserHandle.getUserId(callingUid) != userId
                && callingUid != android.os.Process.ROOT_UID
                && callingUid != android.os.Process.SYSTEM_UID
                && mPermissions.checkProcessPermission("android.permission.INTERACT_ACROSS_USERS_FULL",
                        Binder.getCallingPid(), callingUid) != PackageManager.PERMISSION_GRANTED
                && mPermissions.checkProcessPermission("android.permission.INTERACT_ACROSS_USERS",
                        Binder.getCallingPid(), callingUid) != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("Package access requires cross-user permission");
        }
    }

    private static void checkEnabledState(int state) {
        if (state != PackageManager.COMPONENT_ENABLED_STATE_DEFAULT
                && state != PackageManager.COMPONENT_ENABLED_STATE_ENABLED
                && state != PackageManager.COMPONENT_ENABLED_STATE_DISABLED
                && state != PackageManager.COMPONENT_ENABLED_STATE_DISABLED_USER
                && state != PackageManager.COMPONENT_ENABLED_STATE_DISABLED_UNTIL_USED) {
            throw new IllegalArgumentException("Invalid new component state: " + state);
        }
    }

    /** Keep the existing identity boundary; changing an app never trusts callingPackage. */
    private void checkEnabledPackage(String packageName) {
        ApkPackage p = get(packageName);
        if (p == null || isRemovalPending(p.packageName)) {
            throw new IllegalArgumentException("Unknown package: " + packageName);
        }
        int callingUid = Binder.getCallingUid();
        if (callingUid != p.uid() && callingUid != android.os.Process.SYSTEM_UID
                && callingUid != android.os.Process.ROOT_UID
                && Binder.getCallingPid() != android.os.Process.myPid()
                && mPermissions.checkProcessPermission(
                        "android.permission.CHANGE_COMPONENT_ENABLED_STATE",
                        Binder.getCallingPid(), callingUid) != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("Attempt to change component state; pid="
                    + Binder.getCallingPid() + ", uid=" + callingUid
                    + ", package=" + packageName);
        }
    }

    /** Whether the package declares the component (activity or alias, service, receiver, provider). */
    private boolean hasComponent(ComponentName component) {
        ApkPackage p = get(component.getPackageName());
        if (p == null) return false;
        long all = PackageManager.MATCH_DISABLED_COMPONENTS;
        String name = component.getClassName();
        if (p.activityInfo(name, all) != null || p.serviceInfo(name, all) != null
                || p.receiverInfo(name, all) != null) {
            return true;
        }
        for (ProviderInfo info : p.providers(all)) {
            if (name.equals(info.name)) return true;
        }
        return false;
    }

    @Override
    public int getApplicationEnabledSetting(String packageName, int userId) {
        // Unlike the component getter, AOSP checks user existence before permissions.
        if (userId != 0) return PackageManager.COMPONENT_ENABLED_STATE_DISABLED;
        enforceCrossUser(userId);
        ApkPackage installed = get(packageName);
        if (installed != null) return installed.applicationEnabledState();
        if (BrowserPackageSupport.isBrowserPackage(packageName)
                || uriHandlerPackage(packageName)) {
            return PackageManager.COMPONENT_ENABLED_STATE_ENABLED;
        }
        throw new IllegalArgumentException("Unknown package: " + packageName);
    }

    /**
     * The device's system features (docs/e2e.md): a phone-sized window with a mouse
     * (touchscreen and faketouch, matching {@link com.gesher.app.DeviceProfile#configuration()},
     * both orientations) and App Widgets ({@link AppWidgetService}, with Gesher Widgets as
     * the device's host; docs/app-widgets.md).
     * FEATURE_WIFI follows the real WLAN adapters (docs/wifi.md); no Wi-Fi Direct, Aware,
     * RTT or Passpoint feature is claimed. Sensors follow the ones SensorManager lists
     * ({@link #addSensorFeatures}). Telephony (docs/telephony.md) is there only when
     * Windows reports a cellular (WWAN) modem at boot: telephony, subscription, radio
     * access and data, plus GSM for a 3GPP modem; never calling or messaging. FEATURE_NFC
     * is there when a reader the user marked as the PC's NFC reader is present
     * ({@link #addNfcFeatures}). Bluetooth
     * (docs/bluetooth.md) is there when the host has a radio: FEATURE_BLUETOOTH with an
     * adapter, FEATURE_BLUETOOTH_LE when Windows reports LE support (apps such as
     * companion apps check it before anything else). Cameras follow the real devices
     * ({@link #addCameraFeatures}): FEATURE_CAMERA_AUTOFOCUS only when the camera reported
     * as FEATURE_CAMERA (the rear one) really focuses automatically. FEATURE_MICROPHONE is there when Windows has an audio
     * capture endpoint, the input AudioRecord and AudioManager report. FEATURE_LOCATION and
     * FEATURE_LOCATION_NETWORK describe {@link LocationManagerService}'s network provider,
     * which is always registered (Windows' location service, with the IP fallback);
     * FEATURE_LOCATION_GPS only when Windows has a GNSS receiver ({@link
     * WindowsLocation#hasGnssReceiver}). Google Play filters
     * on these (a RECORD_AUDIO or location permission implies the feature unless the app
     * marks it not required), so an absent one hides an app the device can run.
     * FEATURE_SECURE_LOCK_SCREEN follows Windows Hello ({@link #addSecureLockScreenFeature}).
     * The rest (docs/system-features.md lists every SDK feature and why it is or is not
     * here) follow what Windows has when the system server starts: FEATURE_WEBVIEW with a
     * WebView2 Runtime behind android.webkit.WebView ({@link #addWebViewFeature}),
     * FEATURE_AUDIO_OUTPUT with an audio render endpoint or jack, FEATURE_ETHERNET with a
     * wired Ethernet interface, the touchscreen's multitouch features with a touch
     * digitizer's contacts ({@link #addHostHardwareFeatures}), and FEATURE_RAM_NORMAL as
     * AOSP's SystemConfig adds it for a device that is not low-RAM. The OpenGL ES version
     * is not a named feature ({@link #getSystemAvailableFeatures}).
     */
    static final android.util.ArrayMap<String, android.content.pm.FeatureInfo> FEATURES =
            new android.util.ArrayMap<>();

    static {
        // App Widgets: AppWidgetService discovers providers and binds widgets for hosts,
        // and Gesher Widgets is the device's host (docs/app-widgets.md).
        for (String name : new String[] {PackageManager.FEATURE_APP_WIDGETS,
                PackageManager.FEATURE_TOUCHSCREEN,
                PackageManager.FEATURE_FAKETOUCH, PackageManager.FEATURE_SCREEN_PORTRAIT,
                PackageManager.FEATURE_SCREEN_LANDSCAPE}) {
            android.content.pm.FeatureInfo f = new android.content.pm.FeatureInfo();
            f.name = name;
            FEATURES.put(name, f);
        }
        try {
            addBluetoothFeatures(FEATURES, WindowsBluetooth.adapter(0));
        } catch (LinkageError e) {
            // No runtime natives (a host JVM loading the class): no radio to report.
        }
        try {
            addNfcFeatures(FEATURES, WindowsNfc.readerCount());
        } catch (LinkageError e) {
            // No runtime natives (a host JVM loading the class): no reader to report.
        }
        try {
            // The selected-image camera counts while the Control Center's setting is on at
            // the device's start (CameraImageSource): an app may take a "photo" with it.
            addCameraFeatures(FEATURES, CameraImageSource.withPicker(WindowsCamera.devices(),
                    CameraImageFallback.enabled()));
        } catch (LinkageError e) {
            // No runtime natives (a host JVM loading the class): no cameras to report.
        }
        try {
            addMicrophoneFeature(FEATURES, hasAudioInput());
        } catch (LinkageError e) {
            // No runtime natives (a host JVM loading the class): no input to report.
        }
        try {
            addSensorFeatures(FEATURES, WindowsSensors.types());
        } catch (LinkageError e) {
            // No runtime natives (a host JVM loading the class): no sensors to report.
        }
        addLocationFeatures(FEATURES, WindowsLocation.hasGnssReceiver());
        try {
            addSecureLockScreenFeature(FEATURES, DeviceCredential.system().supported());
        } catch (LinkageError e) {
            // No runtime natives (a host JVM loading the class): no verifier to report.
        }
        try {
            addPrintingFeature(FEATURES, PrintManagerService.supported());
        } catch (LinkageError e) {
            // No runtime natives (a host JVM loading the class): no printing to report.
        }
        try {
            // Probe the properties' natives first: ActivityManager's static initializer
            // reads them, and failing there would break the class for the whole process.
            android.os.SystemProperties.getBoolean("ro.config.low_ram", false);
            addMemoryFeature(FEATURES, android.app.ActivityManager.isLowRamDeviceStatic());
        } catch (LinkageError e) {
            // No runtime natives (a host JVM or a bare test process): memory class unknown.
        }
        try {
            addWebViewFeature(FEATURES, com.gesher.app.webview.WebView2Host.runtimeVersion());
        } catch (LinkageError e) {
            // No runtime natives (a host JVM loading the class): no WebView2 to report.
        }
        try {
            addHostHardwareFeatures(FEATURES, WindowsHost.hardwareSummary());
        } catch (LinkageError e) {
            // No runtime natives (a host JVM loading the class): no hardware to report.
        }
        // Telephony only with a cellular modem Windows reported at boot (docs/telephony.md).
        TelephonyService.addTelephonyFeatures(FEATURES, TelephonyService.bootSnapshot());
        // WLAN census bounded to 5 s: a timeout, no wlanapi, a stopped WLAN service or no adapter
        // leaves FEATURE_WIFI out (docs/wifi.md).
        addWifiFeature(FEATURES, com.gesher.net.WindowsWifi.hardware());
        // ro.opengles.version, set before app processes start (they may read it).
        glEsVersion();
    }

    /**
     * FEATURE_SECURE_LOCK_SCREEN when Windows has a credential verifier Gesher can use
     * (Windows Hello on build 22000 or later, set up by the user or not), decided once
     * when the system server starts ({@link DeviceCredential#supported}, ADR 0091).
     */
    static void addSecureLockScreenFeature(
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features,
            boolean supported) {
        if (supported) addFeature(features, PackageManager.FEATURE_SECURE_LOCK_SCREEN);
    }

    /**
     * FEATURE_PRINTING when the runtime prints through Windows (PrintManagerService). It
     * describes the print framework, as on Android, not whether a printer is installed:
     * with none, Windows' print dialog says so and the job is canceled.
     */
    static void addPrintingFeature(
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features, boolean supported) {
        if (supported) addFeature(features, PackageManager.FEATURE_PRINTING);
    }

    /**
     * FEATURE_RAM_LOW or FEATURE_RAM_NORMAL, the one that matches
     * ActivityManager.isLowRamDevice(), as AOSP's SystemConfig adds them.
     */
    public static void addMemoryFeature(
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features,
            boolean lowRam) {
        addFeature(features, lowRam ? PackageManager.FEATURE_RAM_LOW
                : PackageManager.FEATURE_RAM_NORMAL);
    }

    /**
     * FEATURE_WEBVIEW when the WebView2 Runtime that backs android.webkit.WebView
     * (com.gesher.app.webview, docs/webview.md) is installed: {@code runtimeVersion} is
     * its version, null without one (WebViews would stay empty, so none is claimed).
     */
    public static void addWebViewFeature(
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features,
            String runtimeVersion) {
        if (runtimeVersion != null && !runtimeVersion.isEmpty()) {
            addFeature(features, PackageManager.FEATURE_WEBVIEW);
        }
    }

    /**
     * The features of the Windows hardware in {@code summary} (WindowsHost.hardwareSummary:
     * touch contacts, audio render endpoints, wired Ethernet interfaces; null or -1 when
     * unknown, which claims nothing):
     * <ul>
     * <li>FEATURE_TOUCHSCREEN_MULTITOUCH and _DISTINCT with a touch digitizer of two or more
     * contacts, _JAZZHAND with five or more: WM_POINTER touch reaches apps with each contact
     * tracked as its own pointer id (compat/input/translate.cc, up to MAX_POINTERS).
     * <li>FEATURE_AUDIO_OUTPUT with an audio output: a render endpoint that is active or
     * a jack with nothing plugged in (CDD 7.8.2: a device with a speaker or an audio output
     * port reports it). The audio engine's WASAPI sink plays to the default endpoint and,
     * while there is none, retries and follows the one that appears.
     * <li>FEATURE_ETHERNET with a wired Ethernet interface; ConnectivityManager reports its
     * networks as TRANSPORT_ETHERNET.
     * </ul>
     */
    public static void addHostHardwareFeatures(
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features,
            int[] summary) {
        if (summary == null || summary.length < 3) return;
        int contacts = summary[0];
        if (contacts >= 2) {
            addFeature(features, PackageManager.FEATURE_TOUCHSCREEN_MULTITOUCH);
            addFeature(features, PackageManager.FEATURE_TOUCHSCREEN_MULTITOUCH_DISTINCT);
        }
        if (contacts >= 5) {
            addFeature(features, PackageManager.FEATURE_TOUCHSCREEN_MULTITOUCH_JAZZHAND);
        }
        if (summary[1] > 0) addFeature(features, PackageManager.FEATURE_AUDIO_OUTPUT);
        if (summary[2] > 0) addFeature(features, PackageManager.FEATURE_ETHERNET);
    }

    /** How long the system server waits for the OpenGL ES probe at boot (a Direct3D device). */
    static final long GL_PROBE_TIMEOUT_MS = 5000;

    /**
     * {@code probe}'s answer, on a thread of its own, or -2 when it has not answered in
     * {@code timeoutMillis} (a hung display driver must not stop the system server's
     * start; the thread is left to finish or hang, a daemon). An answer that comes after
     * the timeout goes to {@code late}, on the probe's thread. A LinkageError from the probe
     * is thrown here; another failure gives -1.
     *
     * The probe runs while this class is being initialized (FEATURES' static block), so
     * the thread's code (ProbeRun, NativeGlEsProbe) is in classes of their own that never
     * touch PackageManagerService: a static method of this class called from another
     * thread would wait for that initialization to finish, which waits for the probe.
     */
    static int boundedProbe(java.util.function.IntSupplier probe, long timeoutMillis,
            java.util.function.IntConsumer late) {
        ProbeRun run = new ProbeRun(probe, late);
        Thread thread = new Thread(run, "gesher-gles-probe");
        thread.setDaemon(true);
        thread.start();
        final long deadline = System.nanoTime() + timeoutMillis * 1_000_000L;
        synchronized (run.lock) {
            while (run.state == ProbeRun.WAITING) {
                long left = (deadline - System.nanoTime()) / 1_000_000L;
                if (left <= 0) {
                    run.state = ProbeRun.TIMED_OUT;
                    SystemServer.log("OpenGL ES probe: no answer in " + timeoutMillis
                            + " ms; no OpenGL ES version declared until it answers");
                    return -2;
                }
                try {
                    run.lock.wait(left);
                } catch (InterruptedException e) {
                    run.state = ProbeRun.TIMED_OUT;
                    Thread.currentThread().interrupt();
                    return -2;
                }
            }
            if (run.failure instanceof LinkageError) throw (LinkageError) run.failure;
            if (run.failure != null) {
                SystemServer.log("OpenGL ES probe failed: " + run.failure);
                return -1;
            }
            return run.answer;
        }
    }

    /** The probe thread's body (boundedProbe); it references nothing of PackageManagerService. */
    static final class ProbeRun implements Runnable {
        static final int WAITING = 0, ANSWERED = 1, TIMED_OUT = 2;
        final Object lock = new Object();
        private final java.util.function.IntSupplier mProbe;
        private final java.util.function.IntConsumer mLate;
        int state = WAITING;  // guarded by lock
        int answer;           // guarded by lock
        Throwable failure;    // guarded by lock

        ProbeRun(java.util.function.IntSupplier probe, java.util.function.IntConsumer late) {
            mProbe = probe;
            mLate = late;
        }

        @Override
        public void run() {
            int value;
            try {
                value = mProbe.getAsInt();
            } catch (Throwable e) {
                synchronized (lock) {
                    failure = e;
                    if (state == WAITING) state = ANSWERED;
                    lock.notifyAll();
                }
                return;
            }
            boolean afterTimeout;
            synchronized (lock) {
                afterTimeout = state == TIMED_OUT;
                answer = value;
                if (!afterTimeout) state = ANSWERED;
                lock.notifyAll();
            }
            if (afterTimeout && mLate != null) mLate.accept(value);
        }
    }

    /** WindowsHost.glEsVersion, as a class of its own (see boundedProbe). */
    static final class NativeGlEsProbe implements java.util.function.IntSupplier {
        @Override
        public int getAsInt() {
            return WindowsHost.glEsVersion();
        }
    }

    /** The late handler, as a class of its own; it runs once initialization is over. */
    static final class LateGlEsVersion implements java.util.function.IntConsumer {
        @Override
        public void accept(int probed) {
            lateGlEsVersion(probed);
        }
    }

    /**
     * A ro.opengles.version the policy serves: 0x30000 or 0x20000
     * (compat/bionic/egl_gles_version.h, Declaration). Any other preset value (an explicit
     * build.prop line such as 0x30001) is not a declaration: EGL's display choice ignores it
     * as well, and the probed version is declared instead (the ro property cannot change).
     */
    static boolean servedDeclaration(int version) {
        return version == 0x30000 || version == 0x20000;
    }

    /**
     * The probe's answer after its timeout: from now on it is declared (the property for
     * processes started after it, getSystemAvailableFeatures and getDeviceConfigurationInfo);
     * processes started before saw none declared. Nothing changes once a version is known.
     */
    static void lateGlEsVersion(int probed) {
        if (probed <= 0) return;
        synchronized (PackageManagerService.class) {
            if (sGlEsVersionKnown
                    && sGlEsVersion != android.content.pm.FeatureInfo.GL_ES_VERSION_UNDEFINED) {
                return;
            }
            int declared = probed;
            try {
                int property = android.os.SystemProperties.getInt("ro.opengles.version", 0);
                if (property == 0) {
                    android.os.SystemProperties.set("ro.opengles.version", Integer.toString(probed));
                } else if (servedDeclaration(property)) {
                    // Already declared (another process of this boot): stay equal to it.
                    declared = property;
                }
            } catch (RuntimeException | LinkageError e) {
                SystemServer.log("ro.opengles.version not set: " + e);
            }
            probed = declared;
            sGlEsVersion = declared;
            sGlEsVersionKnown = true;
        }
        SystemServer.log("OpenGL ES probe answered after its timeout: 0x" + Integer.toHexString(probed)
                + " declared from now on");
    }

    // Guarded by PackageManagerService.class. No initializers: FEATURES' static block,
    // above, calls glEsVersion before this point of the class's initialization.
    private static boolean sGlEsVersionKnown;
    private static int sGlEsVersion;
    // The boot probe: how long it took (-1 not run) and whether it ran past its bound.
    private static long sGlProbeMillis;
    private static boolean sGlProbeRan;
    private static boolean sGlProbeTimedOut;

    /**
     * The OpenGL ES version the device supports, as AOSP reads it: ro.opengles.version,
     * else FeatureInfo.GL_ES_VERSION_UNDEFINED. On a device the vendor build sets the
     * property; here the first call sets it (for every process of this boot) from what
     * Android's default EGL display runs on (WindowsHost.glEsVersion,
     * docs/system-features.md): ES 3.0 only on a hardware Direct3D 11 device that gives it,
     * ES 2.0 on WARP (capped there, so EGL gives no more) or a GPU without ES 3.0, nothing
     * without ANGLE or a Direct3D device, or while the probe has not answered (it is waited
     * for GL_PROBE_TIMEOUT_MS; a later answer is declared then, lateGlEsVersion). A preset
     * property other than 0x30000/0x20000 is not a declaration (servedDeclaration).
     */
    public static synchronized int glEsVersion() {
        if (sGlEsVersionKnown) return sGlEsVersion;
        int version = android.content.pm.FeatureInfo.GL_ES_VERSION_UNDEFINED;
        try {
            int preset = android.os.SystemProperties.getInt("ro.opengles.version", version);
            if (servedDeclaration(preset)) {
                version = preset;
            } else {
                if (preset != android.content.pm.FeatureInfo.GL_ES_VERSION_UNDEFINED) {
                    SystemServer.log("ro.opengles.version 0x" + Integer.toHexString(preset)
                            + " is not a version Gesher serves (0x30000, 0x20000); declaring the probed one");
                }
                long start = System.nanoTime();
                int probed = boundedProbe(new NativeGlEsProbe(), GL_PROBE_TIMEOUT_MS,
                        new LateGlEsVersion());
                sGlProbeMillis = (System.nanoTime() - start) / 1_000_000L;
                sGlProbeRan = true;
                sGlProbeTimedOut = probed == -2;
                if (probed > 0) {
                    version = probed;
                    if (preset == android.content.pm.FeatureInfo.GL_ES_VERSION_UNDEFINED) {
                        try {
                            android.os.SystemProperties.set("ro.opengles.version",
                                    Integer.toString(probed));
                        } catch (RuntimeException e) {
                            SystemServer.log("ro.opengles.version not set: " + e);
                        }
                    }
                }
            }
        } catch (LinkageError e) {
            // No runtime natives (a host JVM or a bare test process): no properties, no GL.
            version = android.content.pm.FeatureInfo.GL_ES_VERSION_UNDEFINED;
        }
        sGlEsVersion = version;
        sGlEsVersionKnown = true;
        return version;
    }

    /**
     * FEATURE_SENSOR_* for the sensor types SensorManager lists (Windows.Devices.Sensors'
     * accelerometer, gyrometer, magnetometer and light sensor, docs/devices.md), so
     * hasSystemFeature agrees with getDefaultSensor. A rotation vector has no feature.
     * {@link WindowsSensors#types} leaves out Gesher's stationary accelerometer: it is a
     * desktop default, not hardware, so no FEATURE_SENSOR_ACCELEROMETER comes from it.
     */
    public static void addSensorFeatures(android.util.ArrayMap<String, android.content.pm.FeatureInfo> features,
            int[] types) {
        if (types == null) return;
        for (int type : types) {
            switch (type) {
                case android.hardware.Sensor.TYPE_ACCELEROMETER:
                    addFeature(features, PackageManager.FEATURE_SENSOR_ACCELEROMETER);
                    break;
                case android.hardware.Sensor.TYPE_GYROSCOPE:
                    addFeature(features, PackageManager.FEATURE_SENSOR_GYROSCOPE);
                    break;
                case android.hardware.Sensor.TYPE_MAGNETIC_FIELD:
                    addFeature(features, PackageManager.FEATURE_SENSOR_COMPASS);
                    break;
                case android.hardware.Sensor.TYPE_LIGHT:
                    addFeature(features, PackageManager.FEATURE_SENSOR_LIGHT);
                    break;
                default:
                    break;
            }
        }
    }

    /** FEATURE_WIFI when Windows enumerates at least one real WLAN interface. */
    static void addWifiFeature(android.util.ArrayMap<String, android.content.pm.FeatureInfo> features,
            com.gesher.net.WindowsWifi.Hardware hardware) {
        if (hardware != null && hardware.present()) addFeature(features, PackageManager.FEATURE_WIFI);
    }

    /** Whether the audio input has a real device (AudioSystem, compat/media/audio/capture.cc). */
    private static boolean hasAudioInput() {
        android.util.IntArray types = new android.util.IntArray();
        int status = android.media.AudioSystem.getSupportedDeviceTypes(
                android.media.AudioManager.GET_DEVICES_INPUTS, types);
        return status == android.media.AudioSystem.SUCCESS && types.size() > 0;
    }

    /** FEATURE_MICROPHONE when there is an audio input device. */
    public static void addMicrophoneFeature(
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features, boolean input) {
        if (input) addFeature(features, PackageManager.FEATURE_MICROPHONE);
    }

    /**
     * The network location provider's features, and FEATURE_LOCATION_GPS when Windows has
     * a GNSS receiver ({@code gnss}), whose fixes the gps provider then gets.
     */
    public static void addLocationFeatures(
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features, boolean gnss) {
        addFeature(features, PackageManager.FEATURE_LOCATION);
        addFeature(features, PackageManager.FEATURE_LOCATION_NETWORK);
        if (gnss) addFeature(features, PackageManager.FEATURE_LOCATION_GPS);
    }

    /**
     * Report real cameras: a configured rear camera as FEATURE_CAMERA, the others as front
     * cameras (a PC's camera faces the user; CONTRIBUTING.md), without inferred capabilities.
     * FEATURE_CAMERA_AUTOFOCUS describes the FEATURE_CAMERA camera, as on Android: it is
     * there only when a rear camera's driver really focuses automatically
     * ({@link WindowsCamera.Device#autofocus}); a front camera's autofocus does not add it.
     */
    public static void addCameraFeatures(
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features,
            List<WindowsCamera.Device> cameras) {
        if (cameras == null || cameras.isEmpty()) return;
        addFeature(features, PackageManager.FEATURE_CAMERA_ANY);
        for (WindowsCamera.Device camera : cameras) {
            addFeature(features, camera.isRearFacing() ? PackageManager.FEATURE_CAMERA
                    : PackageManager.FEATURE_CAMERA_FRONT);
            if (camera.isRearFacing() && camera.autofocus) {
                addFeature(features, PackageManager.FEATURE_CAMERA_AUTOFOCUS);
            }
        }
    }

    private static void addFeature(
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features, String name) {
        android.content.pm.FeatureInfo f = new android.content.pm.FeatureInfo();
        f.name = name;
        features.put(name, f);
    }

    /**
     * FEATURE_NFC while a reader the user marked as the PC's contactless reader is present
     * when the system server starts: a "+NAME" line in the {@code nfc-readers} file in the
     * desktop Gesher directory (docs/devices.md, "NFC reader mode"). The marking is the
     * user's explicit approval; no reader name or other signal counts a reader by itself
     * (docs/decisions/0099-nfc-reader-mode-over-pcsc.md, CONTRIBUTING.md). The
     * private system server learns the count from the desktop-user host ({@link
     * WindowsNfc#readerCount}). None when it cannot be known ({@code readers} -1). Reader
     * mode is the only NFC operation: no card emulation (FEATURE_NFC_HOST_CARD_EMULATION)
     * or Beam.
     */
    public static void addNfcFeatures(
            android.util.ArrayMap<String, android.content.pm.FeatureInfo> features,
            int readers) {
        if (readers <= 0) return;
        addFeature(features, PackageManager.FEATURE_NFC);
    }

    /** The Bluetooth features of {@code adapter} (none without a radio). */
    static void addBluetoothFeatures(android.util.ArrayMap<String, android.content.pm.FeatureInfo> features,
            WindowsBluetooth.Adapter adapter) {
        if (!adapter.present) return;
        java.util.List<String> names = new java.util.ArrayList<>();
        names.add(PackageManager.FEATURE_BLUETOOTH);
        if (adapter.le()) names.add(PackageManager.FEATURE_BLUETOOTH_LE);
        for (String name : names) {
            android.content.pm.FeatureInfo f = new android.content.pm.FeatureInfo();
            f.name = name;
            features.put(name, f);
        }
    }

    @Override
    public boolean hasSystemFeature(String name, int version) {
        android.content.pm.FeatureInfo f = FEATURES.get(name);
        return f != null && version <= f.version;
    }

    @Override
    public ParceledListSlice<android.content.pm.FeatureInfo> getSystemAvailableFeatures() {
        // As AOSP: the named features, then one unnamed entry with the OpenGL ES version.
        ArrayList<android.content.pm.FeatureInfo> list = new ArrayList<>(FEATURES.size() + 1);
        list.addAll(FEATURES.values());
        android.content.pm.FeatureInfo gles = new android.content.pm.FeatureInfo();
        gles.reqGlEsVersion = glEsVersion();
        list.add(gles);
        return new ParceledListSlice<>(list);
    }

    @Override
    public String getNameForUid(int uid) {
        if (mPackages.size() < UID_INDEX_MIN_PACKAGES) return nameForUid(uid, false);
        PackageVisibility metadata = uid == android.os.Process.SYSTEM_UID || uid == android.os.Process.SHELL_UID
                ? null : uidMetadata();
        return metadata == null ? nameForUid(uid, false)
                : packageUidName(metadata.firstPackageForUid(uid), uid, false);
    }

    private static final int UID_INDEX_MIN_PACKAGES = 16;
    private static final int UID_BATCH_MIN_PACKAGES = 32;
    private static final int UID_BATCH_MIN = 16;

    @Override
    public String[] getNamesForUids(int[] uids) {
        // AOSP distinguishes an absent input from positional unknown UID answers.
        if (uids == null || uids.length == 0) return null;
        String[] names = new String[uids.length];
        if (mPackages.size() < UID_INDEX_MIN_PACKAGES) {
            for (int i = 0; i < uids.length; i++) names[i] = nameForUid(uids[i], true);
            return names;
        }
        PackageVisibility metadata = uidMetadata();
        if (metadata != null) {
            for (int i = 0; i < uids.length; i++) {
                int uid = uids[i];
                names[i] = uid == android.os.Process.SYSTEM_UID || uid == android.os.Process.SHELL_UID
                        ? nameForUid(uid, true) : packageUidName(metadata.firstPackageForUid(uid), uid, true);
            }
            return names;
        }
        if (uids.length >= UID_BATCH_MIN) {
            Map<String, ApkPackage> packages = mPackages;
            if (packages.size() >= UID_BATCH_MIN_PACKAGES) {
                fillUidNames(uids, names, packages);
                return names;
            }
        }
        for (int i = 0; i < uids.length; i++) {
            names[i] = nameForUid(uids[i], true);
        }
        return names;
    }

    private String nameForUid(int uid, boolean bulk) {
        if (uid == android.os.Process.SYSTEM_UID) {
            return sharedUidName("android.uid.system", uid, bulk);
        }
        if (uid == android.os.Process.SHELL_UID) {
            return sharedUidName("android.uid.shell", uid, bulk);
        }
        for (ApkPackage pkg : mPackages.values()) {
            if (pkg.uid() != uid) continue;
            String shared = pkg.sharedUserId();
            if (shared == null || shared.isEmpty()) return pkg.packageName;
            return sharedUidName(shared, uid, bulk);
        }
        return null;
    }

    private static String packageUidName(ApkPackage pkg, int uid, boolean bulk) {
        if (pkg == null) return null;
        String shared = pkg.sharedUserId();
        return shared == null || shared.isEmpty() ? pkg.packageName : sharedUidName(shared, uid, bulk);
    }

    /** One cold batch owns only its requested UID keys, never a retained registry index. */
    private static void fillUidNames(int[] uids, String[] names, Map<String, ApkPackage> packages) {
        int[] requested = null;
        int count = 0, uniformUid = 0;
        for (int i = 0; i < uids.length; i++) {
            int uid = uids[i];
            if (uid == android.os.Process.SYSTEM_UID) {
                names[i] = sharedUidName("android.uid.system", uid, true);
            } else if (uid == android.os.Process.SHELL_UID) {
                names[i] = sharedUidName("android.uid.shell", uid, true);
            } else {
                if (count == 0) uniformUid = uid;
                else if (requested == null && uid != uniformUid) {
                    requested = new int[uids.length];
                    java.util.Arrays.fill(requested, 0, count, uniformUid);
                }
                if (requested != null) requested[count] = uid;
                count++;
            }
        }
        if (count == 0) return;
        if (requested == null) {
            // A repeated UID, possibly mixed with core identities, needs one scan
            // and no key/match arrays. Preserve the first admitted owner.
            String name = null;
            for (ApkPackage pkg : packages.values()) {
                if (pkg.uid() == uniformUid) { name = packageUidName(pkg, uniformUid, true); break; }
            }
            for (int i = 0; i < names.length; i++) if (names[i] == null) names[i] = name;
            return;
        }
        // Sort once and compact duplicates: reverse-ordered large inputs must
        // not introduce quadratic sparse-array insertion or box every APK UID.
        java.util.Arrays.sort(requested, 0, count);
        int unique = 1;
        for (int i = 1; i < count; i++) {
            if (requested[i] != requested[unique - 1]) requested[unique++] = requested[i];
        }
        ApkPackage[] matches = new ApkPackage[unique];
        int remaining = unique;
        for (ApkPackage pkg : packages.values()) {
            int index = java.util.Arrays.binarySearch(requested, 0, unique, pkg.uid());
            if (index < 0 || matches[index] != null) continue;
            matches[index] = pkg;
            if (--remaining == 0) break;
        }
        for (int i = 0; i < uids.length; i++) {
            if (names[i] != null) continue;
            int index = java.util.Arrays.binarySearch(requested, 0, unique, uids[i]);
            names[i] = packageUidName(index < 0 ? null : matches[index], uids[i], true);
        }
    }

    /**
     * Borrow only an already-built, current visibility index. UID ownership lasts
     * until registry publication, so a filtered pending-removal view cannot serve
     * these APIs. Cold and small queries keep the direct path; no view is built here.
     */
    private PackageVisibility uidMetadata() {
        VisibilitySnapshot snapshot = mVisibilitySnapshot;
        if (snapshot == null || !snapshot.uidLookupSuitable || snapshot.packages != mPackages
                || snapshot.removing != mRemoving || !snapshot.removing.isEmpty()) return null;
        PackageVisibility installed = snapshot.installedPackages;
        return installed != null ? installed : snapshot.publicPackages;
    }

    private static String sharedUidName(String shared, int uid, boolean bulk) {
        // AOSP distinguishes the singular UID identity from the bulk diagnostic name.
        return bulk ? "shared:" + shared : shared + ":" + android.os.UserHandle.getAppId(uid);
    }

    @Override
    public String[] getPackagesForUid(int uid) {
        if (uid == android.os.Process.SYSTEM_UID) return new String[] {"android"};
        if (uid == android.os.Process.SHELL_UID) return new String[] {"com.android.shell"};
        PackageVisibility metadata = mPackages.size() < UID_INDEX_MIN_PACKAGES ? null : uidMetadata();
        if (metadata != null) return metadata.installedPackageNamesForUid(uid);
        List<String> result = new ArrayList<>();
        for (ApkPackage pkg : mPackages.values()) if (pkg.uid() == uid) result.add(pkg.packageName);
        return result.isEmpty() ? null : result.toArray(new String[0]);
    }

    @Override
    public int getPackageUid(String name, long flags, int userId) {
        if (userId != 0) return -1;
        if ("android".equals(name)) return android.os.Process.SYSTEM_UID;
        if ("com.android.shell".equals(name)) return android.os.Process.SHELL_UID;
        ApplicationInfo info = getApplicationInfo(name, flags, userId);
        return info == null ? -1 : info.uid;
    }

    @Override
    public boolean[] canPackageQuery(String sourcePackageName, String[] targetPackageNames,
            int userId) {
        // Keep Android's positional result and nonexistent-user ordering, including
        // the null-array failure before looking up a user or package.
        boolean[] result = new boolean[targetPackageNames.length];
        if (userId != 0) return result;
        int callingUid = Binder.getCallingUid();
        if (android.os.UserHandle.getUserId(callingUid) != userId
                && callingUid != android.os.Process.ROOT_UID
                && callingUid != android.os.Process.SYSTEM_UID
                && mPermissions.checkProcessPermission("android.permission.INTERACT_ACROSS_USERS_FULL",
                        Binder.getCallingPid(), callingUid) != PackageManager.PERMISSION_GRANTED
                && mPermissions.checkProcessPermission("android.permission.INTERACT_ACROSS_USERS",
                        Binder.getCallingPid(), callingUid) != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("canPackageQuery requires cross-user permission");
        }
        PackageVisibility visibility = packageVisibility();
        boolean missing = !visibility.contains(sourcePackageName)
                || !visibility.canSee(callingUid, sourcePackageName);
        for (String target : targetPackageNames) {
            if (!missing && (!visibility.contains(target) || !visibility.canSee(callingUid, target))) {
                missing = true;
            }
        }
        if (missing) {
            throw new android.os.ParcelableException(new PackageManager.NameNotFoundException(
                    "Package(s) " + sourcePackageName + " and/or "
                            + java.util.Arrays.toString(targetPackageNames) + " not found."));
        }
        int sourceUid = visibility.uid(sourcePackageName);
        for (int i = 0; i < result.length; i++) {
            result[i] = visibility.canSee(sourceUid, targetPackageNames[i]);
        }
        return result;
    }

    /** Resolves the authorized APK from the same snapshot used to check its visibility. */
    ApkPackage getVisibleSearchPackage(int callingUid, String callerPackage, String packageName) {
        if (callingUid < 0 || android.os.UserHandle.getUserId(callingUid) != 0) return null;
        PackageVisibility visibility = packageVisibility();
        if (!visibility.contains(callerPackage)) return null;
        // Legacy Binder assigns 10000 to unrelated processes. The authenticated
        // package still distinguishes their manifest queries and compatibility rules.
        boolean visible = GmsSignatureSpoofing.isEnabled() || "android".equals(callerPackage)
                ? visibility.uid(callerPackage) == callingUid && visibility.canSee(callingUid, packageName)
                : visibility.canSeeFromPackage(callerPackage, packageName);
        return visible ? visibility.apk(packageName) : null;
    }

    private static final class VisibilitySnapshot {
        final Map<String, ApkPackage> packages, removing, visible;
        final boolean uidLookupSuitable;
        volatile PackageVisibility publicPackages, installedPackages;

        VisibilitySnapshot(Map<String, ApkPackage> packages, Map<String, ApkPackage> removing) {
            this.packages = packages;
            this.removing = removing;
            // Visibility reserves android's table position before inserting APKs.
            // A real non-system-UID owner must keep the registry's identity order.
            ApkPackage platform = packages.get("android");
            uidLookupSuitable = packages.size() >= UID_INDEX_MIN_PACKAGES
                    && (platform == null || platform.uid() == android.os.Process.SYSTEM_UID);
            if (removing.isEmpty()) visible = packages;
            else {
                visible = new LinkedHashMap<>(packages);
                for (String name : removing.keySet()) visible.remove(name);
            }
        }
    }

    private PackageVisibility packageVisibility() { return packageVisibility(true); }

    /** Reuse admitted metadata only; installer attribution and resource policy stay live. */
    private PackageVisibility packageVisibility(boolean includeHostDefinitions) {
        VisibilitySnapshot snapshot;
        synchronized (this) {
            snapshot = mVisibilitySnapshot;
            if (snapshot == null || snapshot.packages != mPackages || snapshot.removing != mRemoving) {
                mVisibilitySnapshot = snapshot = new VisibilitySnapshot(mPackages, mRemoving);
            }
            PackageVisibility cached = includeHostDefinitions
                    ? snapshot.publicPackages : snapshot.installedPackages;
            if (cached != null) return cached;
        }
        // Keep construction outside this method's monitor. Callers that already
        // hold the package monitor retain their original locking behavior.
        boolean browser = includeHostDefinitions
                && !snapshot.packages.containsKey(BrowserPackageSupport.PACKAGE)
                && !snapshot.removing.containsKey(BrowserPackageSupport.PACKAGE);
        PackageVisibility visibility = new PackageVisibility(snapshot.visible, browser,
                mPermissions::isDeclaredProtectedBroadcast);
        synchronized (this) {
            // A concurrent publication may retire this snapshot during construction.
            // The captured query stays coherent, but must not retain retired metadata.
            if (mVisibilitySnapshot == snapshot) {
                PackageVisibility existing = includeHostDefinitions
                        ? snapshot.publicPackages : snapshot.installedPackages;
                if (existing != null) return existing;
                if (includeHostDefinitions) snapshot.publicPackages = visibility;
                else snapshot.installedPackages = visibility;
            }
        }
        return visibility;
    }

    @Override
    public int[] getPackageGids(String packageName, long flags, int userId) {
        // Gesher assigns package UIDs but no supplementary Linux groups. Null
        // means an unknown package to ApplicationPackageManager, not "no groups",
        // and makes even a query about the caller's own installed app throw.
        if (userId != 0 || isRemovalPending(packageName)) return null;
        if ("android".equals(packageName)) return new int[0];
        ApkPackage pkg = get(packageName);
        if (pkg == null || ((flags & PackageManager.MATCH_SYSTEM_ONLY) != 0 && !pkg.isSystemAddon())) {
            return null;
        }
        return new int[0];
    }

    @Override
    public int checkSignatures(String first, String second, int userId) {
        PackageInfo a = getPackageInfo(first, PackageManager.GET_SIGNATURES, userId);
        PackageInfo b = getPackageInfo(second, PackageManager.GET_SIGNATURES, userId);
        if (a == null || b == null) return PackageManager.SIGNATURE_UNKNOWN_PACKAGE;
        if (a.signatures == null) return b.signatures == null ? PackageManager.SIGNATURE_NEITHER_SIGNED : PackageManager.SIGNATURE_FIRST_NOT_SIGNED;
        if (b.signatures == null) return PackageManager.SIGNATURE_SECOND_NOT_SIGNED;
        java.util.Set<Signature> aa = new java.util.HashSet<>(java.util.Arrays.asList(a.signatures));
        java.util.Set<Signature> bb = new java.util.HashSet<>(java.util.Arrays.asList(b.signatures));
        return aa.equals(bb) ? PackageManager.SIGNATURE_MATCH : PackageManager.SIGNATURE_NO_MATCH;
    }

    @Override
    public int checkUidSignatures(int first, int second) {
        String[] a = getPackagesForUid(first), b = getPackagesForUid(second);
        if (a == null || b == null) return PackageManager.SIGNATURE_UNKNOWN_PACKAGE;
        if (first == second) return PackageManager.SIGNATURE_MATCH;
        for (String aa : a) for (String bb : b) {
            if (checkSignatures(aa, bb, 0) != PackageManager.SIGNATURE_MATCH) return PackageManager.SIGNATURE_NO_MATCH;
        }
        return PackageManager.SIGNATURE_MATCH;
    }

    @Override
    public boolean hasSigningCertificate(String name, byte[] certificate, int type) {
        if (certificate == null) return false;
        PackageInfo info = getPackageInfo(name, PackageManager.GET_SIGNING_CERTIFICATES, 0);
        if (info == null || info.signingInfo == null) return false;
        Signature[] signatures = info.signingInfo.hasMultipleSigners()
                ? info.signingInfo.getApkContentsSigners() : info.signingInfo.getSigningCertificateHistory();
        if (signatures == null) return false;
        for (Signature signature : signatures) {
            byte[] bytes = signature.toByteArray();
            if (type == PackageManager.CERT_INPUT_SHA256) {
                try { bytes = java.security.MessageDigest.getInstance("SHA-256").digest(bytes); }
                catch (java.security.NoSuchAlgorithmException e) { throw new AssertionError(e); }
            } else if (type != PackageManager.CERT_INPUT_RAW_X509) return false;
            if (java.util.Arrays.equals(bytes, certificate)) return true;
        }
        return false;
    }

    @Override public boolean hasUidSigningCertificate(int uid, byte[] certificate, int type) {
        String[] packages = getPackagesForUid(uid);
        if (packages != null) for (String pkg : packages) if (hasSigningCertificate(pkg, certificate, type)) return true;
        return false;
    }
    @Override public int checkPermission(String permission, String pkg, int userId) {
        return mPermissions.checkPermission(pkg, permission, "default:0", userId);
    }
    @Override public int checkUidPermission(String permission, int uid) {
        return mPermissions.checkUidPermission(uid, permission, 0);
    }
    @Override public void grantRuntimePermission(String pkg, String permission, int userId) {
        mPermissions.grantRuntimePermission(pkg, permission, "default:0", userId);
    }
    @Override public PermissionGroupInfo getPermissionGroupInfo(String name, int flags) {
        return mPermissions.getPermissionGroupInfo(name, flags);
    }

    @Override
    public boolean canRequestPackageInstalls(String packageName, int userId) {
        if (userId != 0 || packageName == null) return false;
        // The answer reveals a user decision. Authenticate the attached installation,
        // not merely its numeric UID: a retired process retains that UID after reinstall.
        // Capture the ATM identity before taking PM, then read one current generation.
        int callingUid = Binder.getCallingUid();
        // Standalone mode serves the app in this process; a local PID is not authority.
        if (callingUid != android.os.Process.SYSTEM_UID
                && callingUid != android.os.Process.ROOT_UID) {
            ApkPackage caller = installSourceCaller(callingUid);
            synchronized (this) {
                ApkPackage owner = get(packageName);
                if (caller == null || owner == null || get(caller.packageName) != caller
                        || isRemovalPending(caller.packageName) || caller.uid() != callingUid
                        || !sameInstallSourceIdentity(caller, owner)) {
                    throw new SecurityException("Caller does not own package " + packageName);
                }
                return canRequestPackageInstallsInternal(packageName);
            }
        }
        return canRequestPackageInstallsInternal(packageName);
    }

    /** canRequestPackageInstalls for the server's own use (no caller to check). */
    boolean canRequestPackageInstallsInternal(String packageName) {
        if (packageName == null || isRemovalPending(packageName)) return false;
        if ("android".equals(packageName)) {
            return true;
        }
        ApkPackage pkg = get(packageName);
        // Android exposes this capability only to installers targeting O or later that
        // request REQUEST_INSTALL_PACKAGES. As in AOSP (canRequestPackageInstallsInternal,
        // ExternalSourcesPolicy) an INSTALL_PACKAGES holder may; any other app only once
        // the user allowed "Install unknown apps" (OP_REQUEST_INSTALL_PACKAGES MODE_ALLOWED),
        // which Gesher's Control Center offers (SpecialAccess). PackageInstallerService
        // still asks the host for fresh consent on every commit, whatever this answers.
        if (pkg == null || pkg.parsed.getTargetSdkVersion() < android.os.Build.VERSION_CODES.O
                || !pkg.parsed.getRequestedPermissions()
                        .contains(android.Manifest.permission.REQUEST_INSTALL_PACKAGES)) {
            return false;
        }
        if (mPermissions.checkPermission(packageName, android.Manifest.permission.INSTALL_PACKAGES)
                == PackageManager.PERMISSION_GRANTED) {
            return true;
        }
        return appOps().checkRawMode(android.app.AppOpsManager.OP_REQUEST_INSTALL_PACKAGES,
                pkg.uid(), packageName) == android.app.AppOpsManager.MODE_ALLOWED;
    }

    @Override
    public String getInstallerPackageName(String packageName) {
        InstallSourceInfo info = getInstallSourceInfo(packageName,
                android.os.UserHandle.getUserId(Binder.getCallingUid()));
        if (info == null) throw new IllegalArgumentException("Unknown package: " + packageName);
        return info.getInstallingPackageName();
    }

    /** Capture the actual attached code before entering Installer or PM (ATM calls PM). */
    private ApkPackage installSourceCaller(int uid) {
        ActivityTaskManagerService atm = mInstallSourceAtm;
        return atm == null ? null : atm.authenticatedPackageCodeForPid(Binder.getCallingPid(), uid);
    }

    @Override
    public InstallSourceInfo getInstallSourceInfo(String packageName, int userId) {
        Objects.requireNonNull(packageName);
        enforceCrossUser(userId);
        if (userId != 0) return null;
        int uid = Binder.getCallingUid();
        ApkPackage caller = installSourceCaller(uid);
        synchronized (this) {
            ApkPackage target = get(packageName);
            if (isRemovalPending(packageName) || (target == null && !"android".equals(packageName)
                    && !BrowserPackageSupport.isBrowserPackage(packageName))) {
                return null;
            }
            // Revalidate the authenticated caller under the same lock as target, source, UID and
            // removal state. A replacement between ATM authentication and this snapshot confers
            // no authority to disclose retired history. This path is O(1) for the target itself.
            boolean sameAppCaller = caller != null && target != null
                    && get(caller.packageName) == caller && !isRemovalPending(caller.packageName)
                    && caller.uid() == uid && sameInstallSourceIdentity(caller, target);
            boolean core = uid >= 0 && android.os.UserHandle.getAppId(uid)
                    < android.os.Process.FIRST_APPLICATION_UID;
            PackageVisibility visibility = core || sameAppCaller ? null : packageVisibility();
            if (visibility != null && !visibility.canSee(uid, packageName)) return null;
            PackageInstallSource source = target == null ? PackageInstallSource.UNKNOWN : target.installSource();
            String installer = null, initiator = null;
            if (source.isInstaller(get(source.installer())) && !isRemovalPending(source.installer())
                    && (visibility == null || visibility.canSee(uid, source.installer()))) {
                installer = source.installer();
            }
            if (source.isInitiator(get(source.initiator())) && !isRemovalPending(source.initiator())) {
                // A reassignment never makes the initiator's visibility depend on the new installer.
                if (visibility == null || visibility.canSee(uid, source.initiator())) initiator = source.initiator();
            } else if (sameAppCaller) {
                // AOSP's isCallerSameApp includes admitted shared-user peers. Current
                // attached code and group membership exclude legacy numeric collisions.
                initiator = source.initiator();
            }
            return new InstallSourceInfo(initiator, initiator == null ? null : source.signingInfo(),
                    null, installer, null, source.category());
        }
    }

    @Override
    public void setInstallerPackageName(String targetPackage, String installerPackageName) {
        int uid = Binder.getCallingUid();
        CallerIdentity callers = mInstallSourceCallers;
        if (callers == null) throw new SecurityException("Unknown calling UID: " + uid);
        // Never enter ATM while holding Installer or PM. Currentness is checked again below.
        String name = callers.callerPackage();
        ApkPackage caller = installSourceCaller(uid);
        boolean system = "android".equals(name) && uid == android.os.Process.SYSTEM_UID;
        if ((!system && (caller == null || !name.equals(caller.packageName))) || android.os.UserHandle.getUserId(uid) != 0) {
            throw new SecurityException("Unknown calling UID: " + uid);
        }
        Installer storage = mInstallSourceStorage;
        if (storage == null) throw new IllegalStateException("Package metadata storage is not attached");
        synchronized (storage) {
            synchronized (this) {
                if (!system && (get(name) != caller || caller.uid() != uid || isRemovalPending(name))) {
                    throw new SecurityException("Calling package changed during installer reassignment");
                }
                PackageVisibility visibility = packageVisibility();
                ApkPackage target = get(targetPackage);
                if (target == null || isRemovalPending(targetPackage)
                        || !visibility.canSee(uid, targetPackage)) {
                    throw new IllegalArgumentException("Unknown target package: " + targetPackage);
                }
                ApkPackage installer = installerPackageName == null ? null : get(installerPackageName);
                if (installerPackageName != null && (installer == null
                        || isRemovalPending(installerPackageName)
                        || !visibility.canSee(uid, installerPackageName))) {
                    throw new IllegalArgumentException("Unknown installer package: " + installerPackageName);
                }
                SigningDetails signing = system ? SigningDetails.UNKNOWN : caller.verifiedSigningDetails();
                int targetSdk = system ? android.os.Build.VERSION.SDK_INT : caller.parsed.getTargetSdkVersion();
                if (!system && caller.sharedUserId() != null && !caller.sharedUserId().isEmpty()) {
                    // AOSP retains the shared signing identity across member removals;
                    // rebuilding it from the remaining APKs could roll a rotated signer back.
                    signing = PackageUids.sharedSigningDetails(caller);
                    // The compatibility exception is enabled only for every current member.
                    for (ApkPackage peer : mPackages.values()) {
                        if (peer == caller || isRemovalPending(peer.packageName)
                                || !sameInstallSourceIdentity(caller, peer)) continue;
                        targetSdk = Math.min(targetSdk, peer.parsed.getTargetSdkVersion());
                    }
                }
                if (installer != null && !sameCurrentSignatures(signing, installer)) {
                    throw new SecurityException("Caller does not have same cert as new installer package "
                            + installerPackageName);
                }
                PackageInstallSource source = target.installSource();
                ApkPackage previous = get(source.installer());
                if (source.isInstaller(previous) && !isRemovalPending(previous.packageName)) {
                    if (!sameCurrentSignatures(signing, previous)) {
                        throw new SecurityException("Caller does not have same cert as old installer package "
                                + previous.packageName);
                    }
                } else if (!system && !mPermissions.granted(android.Manifest.permission.INSTALL_PACKAGES, name)) {
                    // AOSP change 150857253: denial on every SDK; R+ reports SecurityException.
                    if (targetSdk >= android.os.Build.VERSION_CODES.R) {
                        throw new SecurityException("Neither user " + uid + " nor current process has "
                                + android.Manifest.permission.INSTALL_PACKAGES);
                    }
                    return;
                }
                try {
                    storage.persistInstallSource(target, source.withInstaller(installer));
                } catch (java.io.IOException failure) {
                    throw new IllegalStateException("Cannot persist installer attribution", failure);
                }
            }
        }
    }

    /** Called with PM locked after checking current installations; admission verified shared signers. */
    static boolean sameInstallSourceIdentity(ApkPackage first, ApkPackage second) {
        if (first == second) return true;
        String group = first.sharedUserId();
        return first.uid() == second.uid() && group != null && !group.isEmpty()
                && group.equals(second.sharedUserId());
    }

    /** PackageManagerServiceUtils.compareSignatures uses current certs, not rotation capability. */
    private static boolean sameCurrentSignatures(SigningDetails caller, ApkPackage installer) {
        Signature[] first = caller == null || caller == SigningDetails.UNKNOWN ? null : caller.getSignatures();
        Signature[] second = installer.verifiedSignatures();
        return first != null && second != null && first.length == second.length
                && new java.util.HashSet<>(java.util.Arrays.asList(first))
                        .equals(new java.util.HashSet<>(java.util.Arrays.asList(second)));
    }

    private volatile CallerIdentity mInstallSourceCallers;
    private volatile ActivityTaskManagerService mInstallSourceAtm;
    private volatile Installer mInstallSourceStorage;
    private volatile PackageResourceAccess mResourceAccess;

    void attachInstallSourceCallers(ActivityTaskManagerService atm) {
        mInstallSourceAtm = atm;
        mInstallSourceCallers = new CallerIdentity(this, atm);
        synchronized (this) {
            if (mResourceAccess == null && SystemServer.isProtectedDevice()) {
                try { mResourceAccess = new PackageResourceAccess(this); }
                catch (Exception failure) {
                    throw new IllegalStateException("Cannot initialize private package resource policy", failure);
                }
            }
        }
    }

    private static RuntimeException resourceFailure(Exception failure) {
        return failure instanceof RuntimeException runtime ? runtime
                : new IllegalStateException("Cannot publish package resource access", failure);
    }
    private void revokeChangedPackageResources(Map<String, ApkPackage> next) {
        if (mResourceAccess == null) return;
        try { mResourceAccess.revokeChanged(next); }
        catch (Exception failure) { throw resourceFailure(failure); }
    }
    private void revokePackageResourceIndex(String packageName) {
        if (mResourceAccess == null) return;
        try { mResourceAccess.revoke(packageName); }
        catch (Exception failure) { throw resourceFailure(failure); }
    }
    private void publishPackageResourceIndexes() {
        if (mResourceAccess == null) return;
        try { mResourceAccess.publishCurrent(); }
        catch (Exception failure) { throw resourceFailure(failure); }
    }
    synchronized void preparePackageResources(ApkPackage pkg) {
        if (mResourceAccess == null) return;
        try { mResourceAccess.prepare(pkg); }
        catch (Exception failure) { throw resourceFailure(failure); }
    }
    /** The widget service holds PM through validating and committing this binding. */
    synchronized boolean validateWidgetBinding(String host, String owner, ApkPackage source, String receiver) {
        ApkPackage reader = get(host);
        return reader != null && source != null && get(source.packageName) == source
                && java.util.Objects.equals(owner, reader.enabledStateOwner())
                && !isRemovalPending(host) && !isRemovalPending(source.packageName)
                && source.componentEnabled(receiver, ApkPackage.ComponentKind.RECEIVER);
    }

    synchronized void attachInstallSourceStorage(Installer installer) {
        if (mInstallSourceStorage != null && mInstallSourceStorage != installer) {
            throw new IllegalStateException("Package metadata storage already attached");
        }
        mInstallSourceStorage = installer;
    }

    private final PackageInstallerService mInstallerService = new PackageInstallerService(this);

    PackageInstallerService packageInstallerService() {
        return mInstallerService;
    }

    private java.io.File appMetadata(String packageName, int userId) {
        if (userId != 0) throw new SecurityException("Only user 0 is supported");
        if (mPermissions.checkProcessPermission("android.permission.GET_APP_METADATA",
                android.os.Binder.getCallingPid(), android.os.Binder.getCallingUid())
                != PackageManager.PERMISSION_GRANTED) throw new SecurityException("App metadata permission required");
        ApkPackage pkg = get(packageName);
        if (pkg == null) throw new android.os.ParcelableException(new PackageManager.NameNotFoundException());
        return new java.io.File(new java.io.File(pkg.apkPath).getParentFile(), InstallSessionMetadata.APP_METADATA);
    }

    @Override public android.os.ParcelFileDescriptor getAppMetadataFd(String packageName, int userId) {
        java.io.File file = appMetadata(packageName, userId);
        if (!file.isFile()) return null;
        try { return android.os.ParcelFileDescriptor.open(file, android.os.ParcelFileDescriptor.MODE_READ_ONLY); }
        catch (java.io.IOException e) { throw new IllegalStateException("App metadata unavailable", e); }
    }

    @Override public int getAppMetadataSource(String packageName, int userId) {
        return appMetadata(packageName, userId).isFile() ? 2 /* INSTALLER */ : 0 /* UNKNOWN */;
    }

    void attachInstaller(ActivityTaskManagerService atm, Installer installer) {
        attachInstallSourceCallers(atm);
        attachInstallSourceStorage(installer);
        mInstallerService.attach(atm, installer);
    }
    private final android.content.pm.IPackageInstaller mInstaller =
            StandIn.of(android.content.pm.IPackageInstaller.class, mInstallerService).asInterface();

    @Override
    public android.content.pm.IPackageInstaller getPackageInstaller() {
        return mInstaller;
    }

    @Override public void deletePackageAsUser(String packageName, int versionCode,
            android.content.pm.IPackageDeleteObserver observer, int userId, int flags) {
        mInstallerService.uninstallLegacy(packageName, versionCode, observer, userId, flags);
    }

    @Override
    public void notifyDexLoad(String loadingPackageName,
            java.util.Map<String, String> classLoaderContextMap, String loaderIsa) {
        // No dexopt to schedule.
    }

    @Override
    public void registerDexModule(String packageName, String dexModulePath,
            boolean isSharedModule, android.content.pm.IDexModuleRegisterCallback callback) {
        // Android 16 deliberately does not register/optimize these modules, but
        // completes the optional callback with failure. An inherited no-op leaves
        // callers waiting forever. The server's existing worker supplies the
        // asynchronous boundary, without retaining a client Binder identity or
        // holding the package monitor while application code runs.
        if (callback == null) return;
        mPackageEventExecutor.execute(() -> {
            try {
                callback.onDexModuleRegistered(dexModulePath, false,
                        "registerDexModule call not supported since Android U");
            } catch (RemoteException | RuntimeException failure) {
                SystemServer.log("dex module callback unavailable: "
                        + failure.getClass().getSimpleName());
            }
        });
    }

    @Override
    public PackageManager.Property getPropertyAsUser(String propertyName,
            String packageName, String className, int userId) {
        Objects.requireNonNull(propertyName);
        Objects.requireNonNull(packageName);
        if (userId != 0 || isRemovalPending(packageName)) return null;
        ApkPackage pkg = get(packageName);
        if (pkg == null) return null;
        if (className == null) return pkg.parsed.getProperties().get(propertyName);
        // Match AOSP PackageProperty's component lookup order. A component property
        // never falls back to a property of the same name on its application.
        for (int type : new int[] {PackageManager.TYPE_ACTIVITY, PackageManager.TYPE_PROVIDER,
                PackageManager.TYPE_RECEIVER, PackageManager.TYPE_SERVICE}) {
            List<? extends ParsedComponent> components = propertyComponents(pkg, type);
            // AOSP's property index retains repeated declarations; the last matching
            // class wins within each component family.
            for (int i = components.size() - 1; i >= 0; i--) {
                ParsedComponent component = components.get(i);
                if (className.equals(component.getName())) {
                    PackageManager.Property property = component.getProperties().get(propertyName);
                    if (property != null) return property;
                }
            }
        }
        return null;
    }

    @Override
    public ParceledListSlice<PackageManager.Property> queryProperty(String propertyName,
            int componentType) {
        Objects.requireNonNull(propertyName);
        List<PackageManager.Property> result = new ArrayList<>();
        if (android.os.UserHandle.getCallingUserId() != 0) return new ParceledListSlice<>(result);
        for (ApkPackage pkg : mPackages.values()) {
            if (isRemovalPending(pkg.packageName)) continue;
            if (componentType == PackageManager.TYPE_APPLICATION) {
                PackageManager.Property property = pkg.parsed.getProperties().get(propertyName);
                if (property != null) result.add(property);
            } else {
                for (ParsedComponent component : propertyComponents(pkg, componentType)) {
                    PackageManager.Property property = component.getProperties().get(propertyName);
                    if (property != null) result.add(property);
                }
            }
        }
        return new ParceledListSlice<>(result);
    }

    private static List<? extends ParsedComponent> propertyComponents(ApkPackage pkg, int type) {
        switch (type) {
            case PackageManager.TYPE_ACTIVITY: return pkg.parsed.getActivities();
            case PackageManager.TYPE_PROVIDER: return pkg.parsed.getProviders();
            case PackageManager.TYPE_RECEIVER: return pkg.parsed.getReceivers();
            case PackageManager.TYPE_SERVICE: return pkg.parsed.getServices();
            default: return java.util.Collections.emptyList();
        }
    }
}
