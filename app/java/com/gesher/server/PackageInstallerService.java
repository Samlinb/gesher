/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.app.ActivityManager;
import android.app.AppOpsManager;
import android.content.ComponentName;
import android.content.Intent;
import android.content.IIntentReceiver;
import android.content.IIntentSender;
import android.content.IntentFilter;
import android.content.IntentSender;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.IPackageInstaller;
import android.content.pm.IPackageInstallerCallback;
import android.content.pm.IPackageInstallerSession;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.PackageParser.PackageParserException;
import android.content.pm.ParceledListSlice;
import android.content.pm.ResolveInfo;
import android.content.pm.Signature;
import android.content.pm.parsing.ApkLite;
import android.content.pm.parsing.ApkLiteParseUtils;
import android.content.pm.parsing.result.ParseResult;
import android.content.pm.parsing.result.ParseTypeImpl;
import android.content.res.AssetFileDescriptor;
import android.graphics.Bitmap;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.os.IBinder;
import android.os.ServiceSpecificException;
import com.gesher.app.shell.AppShell;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.StandardOpenOption;
import java.nio.file.FileVisitResult;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.*;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.ScheduledThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.Supplier;

/** APK sessions with fresh host consent for every commit. No store receives silent-install authority. */
public final class PackageInstallerService extends IPackageInstaller.Default {
    /**
     * Bounds on one session's staged data. A large game is several gigabytes over its
     * asset-pack splits, one of which alone passes 1 GiB. These quotas do not reserve free
     * disk space; normal I/O failure still applies when the host volume is full.
     */
    static final long MAX_FILE_BYTES = 8L * 1024 * 1024 * 1024;
    static final long MAX_SESSION_BYTES = 4 * MAX_FILE_BYTES;
    static final long MAX_DEX_METADATA_BYTES = 64L * 1024 * 1024;
    private static final AtomicInteger TRACE_WRITES = new AtomicInteger();
    private static final AtomicInteger TRACE_WRITE_FAILURES = new AtomicInteger();
    private static final AtomicInteger TRACE_REMOVALS = new AtomicInteger();
    private static final String REMOVED_SUFFIX = ".removed";
    private static final int MAX_SESSIONS = 16, MAX_OWNER_SESSIONS = 4, MAX_FILES = 64;
    static final ComponentName CONFIRM_ACTIVITY =
            new ComponentName("android", "com.gesher.server.InstallConfirmation");
    private static final String CONFIRMATION_TOKEN = "com.gesher.extra.INSTALL_CONFIRMATION_TOKEN";
    /**
     * Android's PackageInstaller InstallStart: the activity that handles ACTION_INSTALL_PACKAGE
     * and ACTION_VIEW of an APK content URI (docs/install-source.md). It has no window; the
     * request becomes a session owned by the requesting app (startInstallIntent).
     */
    static final ComponentName INSTALL_START =
            new ComponentName("android", "com.gesher.server.InstallStart");
    static final String APK_MIME_TYPE = "application/vnd.android.package-archive";
    /** Intent.EXTRA_INSTALL_RESULT, hidden in the framework export. */
    static final String EXTRA_INSTALL_RESULT = "android.intent.extra.INSTALL_RESULT";
    /** An install request's content must arrive within this time (a stalled or hung provider). */
    static final long STAGING_TIMEOUT_MS = 5 * 60 * 1000L;
    private static final IntentFilter[] INSTALL_FILTERS = installFilters();
    /** Server-local test injection for reading an app-process provider's URI (INSTALL_READ_AS_SERVER). */
    interface InstallContent { AssetFileDescriptor open(Uri uri) throws IOException; }
    interface Consent { boolean allow(String installer, String target, long version); }
    interface UninstallConsent { boolean allow(String requester, String target, long version); }
    /**
     * The Windows shell's view of committed session installs and removals (ADR 0028): the
     * Start menu shortcut and URL protocols that gesher-app makes from the launcher. Best
     * effort: a failure is logged and never changes the install or removal result.
     */
    interface DesktopShell {
        void installed(String pkg, String codePath, boolean changed);
        /** Under the publication lock, before removal: what to retire once it is removed. */
        Runnable prepareRemoval(String pkg);
    }
    static final DesktopShell WINDOWS_SHELL = new DesktopShell() {
        @Override public void installed(String pkg, String codePath, boolean changed) {
            AppShell.registerQuietly(pkg, codePath, changed);
            AppShell.registerUrlProtocolsQuietly(pkg, codePath, changed);
        }
        @Override public Runnable prepareRemoval(String pkg) {
            Properties shortcut = AppShell.shortcutOf(pkg);
            Properties protocols = AppShell.urlProtocolsOf(pkg);
            return () -> {
                AppShell.unregisterQuietly(pkg, shortcut);
                AppShell.unregisterUrlProtocolsQuietly(pkg, protocols);
            };
        }
    };

    private final PackageManagerService mPm;
    private final Executor mExecutor;
    private final Consent mConsent;
    private final UninstallConsent mUninstallConsent;
    private final Supplier<String> mTestCaller;
    private final InstallFileBridge.Transport mTransport;
    /** Server-local test injection (tests/dex-services); never exposed through Binder. */
    private volatile DesktopShell mShell = WINDOWS_SHELL;
    private final AtomicInteger mIds = new AtomicInteger(1);
    private final ScheduledThreadPoolExecutor mConfirmationTimer = confirmationTimer();
    private static ScheduledThreadPoolExecutor confirmationTimer() {
        ScheduledThreadPoolExecutor timer = new ScheduledThreadPoolExecutor(1, r -> {
            Thread t = new Thread(r, "package-install-confirmation"); t.setDaemon(true); return t;
        });
        timer.setRemoveOnCancelPolicy(true);
        return timer;
    }
    private final Map<Integer, Session> mSessions = new LinkedHashMap<>();
    private final Map<IBinder, CallbackOwner> mCallbacks = new HashMap<>();
    private final Map<String, String> mPendingRemovals = new HashMap<>();
    private final Executor mCallbackExecutor = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "package-install-callbacks"); t.setDaemon(true); return t;
    });
    private volatile CallerIdentity mCallers;
    private volatile ActivityTaskManagerService mAtm;
    private volatile Installer mInstaller;
    /**
     * Server-local test injection for app-process providers, which a test cannot host; null
     * reads through ActivityManagerService. Server-hosted providers are always read for real.
     */
    private volatile InstallContent mInstallContent;
    /**
     * Copies install request content, off Binder threads. At most MAX_SESSIONS workers; a
     * read still blocked in its provider after its request ended keeps counting against its
     * owner's session quota (mAbandonedReads), so one app cannot exhaust the workers.
     */
    private volatile Executor mStagingExecutor = stagingExecutor();
    /** Owner package to reads whose request ended while their provider call still blocks. Guarded by mSessions. */
    private final Map<String, Integer> mAbandonedReads = new HashMap<>();
    private static Executor stagingExecutor() {
        return new java.util.concurrent.ThreadPoolExecutor(0, MAX_SESSIONS, 30, TimeUnit.SECONDS,
                new java.util.concurrent.SynchronousQueue<>(), r -> {
                    Thread t = new Thread(r, "package-install-staging"); t.setDaemon(true); return t;
                });
    }

    PackageInstallerService(PackageManagerService pm) {
        this(pm, Executors.newSingleThreadExecutor(r -> {
            Thread t = new Thread(r, "package-install-consent"); t.setDaemon(true); return t;
        }), (installer, target, version) -> PermissionRequests.confirm(installer,
                com.gesher.app.locale.UiText.text("install_request", target, version)),
                null, InstallPipeTransport.TRANSPORT,
                (requester, target, version) -> PermissionRequests.confirm(requester,
                        com.gesher.app.locale.UiText.text("removal_request", target, version)));
    }
    /** Server-local test injection; never exposed through Binder, intent extras, or environment. */
    PackageInstallerService(PackageManagerService pm, Executor executor, Consent consent,
            Supplier<String> caller, InstallFileBridge.Transport transport) {
        this(pm, executor, consent, caller, transport, (requester, target, version) -> false);
    }
    PackageInstallerService(PackageManagerService pm, Executor executor, Consent consent,
            Supplier<String> caller, InstallFileBridge.Transport transport, UninstallConsent removal) {
        mPm = pm; mExecutor = executor; mConsent = consent; mTestCaller = caller; mTransport = transport;
        mUninstallConsent = removal;
        pm.onPackageRemoval(this::packageRemoved);
    }
    /** The shell's removal step for {@code pkg}, or nothing to do if it cannot be prepared. */
    private Runnable shellRemoval(String pkg) {
        try {
            Runnable step = mShell.prepareRemoval(pkg);
            return step != null ? step : () -> { };
        } catch (RuntimeException | LinkageError e) {
            SystemServer.log("package shell removal unavailable: " + e.getClass().getSimpleName());
            return () -> { };
        }
    }
    /** Runs a shell step after a committed install or removal; its failure is not the result's. */
    private static void shellStep(String pkg, Runnable step) {
        try {
            step.run();
        } catch (RuntimeException | LinkageError e) {
            SystemServer.log("package shell update failed for " + pkg + ": " + e.getClass().getSimpleName());
        }
    }
    private void packageRemoved(String name) {
        List<Session> sessions;
        synchronized (mSessions) { sessions = new ArrayList<>(mSessions.values()); }
        for (Session session : sessions) if (name.equals(session.owner)) {
            synchronized (session) { session.destroy(); }
        }
        synchronized (mCallbacks) {
            for (CallbackOwner callback : new ArrayList<>(mCallbacks.values())) {
                if (name.equals(callback.pkg)) removeCallback(callback);
            }
        }
    }
    void attach(ActivityTaskManagerService atm, Installer installer) {
        if (mInstaller != null) throw new IllegalStateException("Package installer already attached");
        // Session metadata is not persisted. Only this service's private staging
        // directories survive a crashed server, never installed code or app data.
        File[] stale = new File(Device.dataDir(), "system/install-sessions").listFiles();
        if (stale != null) for (File f : stale) {
            if (f.getName().startsWith("session-") || f.getName().startsWith("commit-")) clean(f);
        }
        mAtm = atm; mCallers = new CallerIdentity(mPm, atm); mInstaller = installer;
    }
    private String caller() {
        if (mTestCaller != null) return mTestCaller.get();
        if (mCallers == null) throw new UnsupportedOperationException("No persistent package installer");
        String name = mCallers.callerPackage();
        if (!"android".equals(name)) {
            // A surviving old process must not acquire a replacement installation's
            // session authority or signer snapshot by resolving only its package name.
            ApkPackage code = mAtm.authenticatedPackageCodeForPid(
                    mCallers.callerPid(), mCallers.callerUid());
            if (code == null || !name.equals(code.packageName)) {
                throw new SecurityException("Installer process belongs to retired package code");
            }
        }
        return name;
    }
    static boolean isConfirmationIntent(Intent intent) {
        return intent != null && PackageInstaller.ACTION_CONFIRM_INSTALL.equals(intent.getAction())
                && CONFIRM_ACTIVITY.equals(intent.getComponent());
    }

    ActivityInfo confirmationInfo() {
        ActivityInfo info = new ActivityInfo();
        info.packageName = CONFIRM_ACTIVITY.getPackageName();
        info.name = CONFIRM_ACTIVITY.getClassName();
        info.enabled = true;
        info.exported = true;
        info.applicationInfo = new ApplicationInfo();
        info.applicationInfo.packageName = info.packageName;
        info.applicationInfo.uid = android.os.Process.SYSTEM_UID;
        info.applicationInfo.enabled = true;
        return info;
    }

    private static IntentFilter[] installFilters() {
        // AOSP PackageInstaller's InstallStart filters, for the content scheme only: an
        // APK typed VIEW or INSTALL_PACKAGE, and an untyped INSTALL_PACKAGE.
        try {
            IntentFilter typed = new IntentFilter();
            typed.addAction(Intent.ACTION_VIEW);
            typed.addAction(Intent.ACTION_INSTALL_PACKAGE);
            typed.addCategory(Intent.CATEGORY_DEFAULT);
            typed.addDataScheme(android.content.ContentResolver.SCHEME_CONTENT);
            typed.addDataType(APK_MIME_TYPE);
            typed.setPriority(1);
            IntentFilter untyped = new IntentFilter(Intent.ACTION_INSTALL_PACKAGE);
            untyped.addCategory(Intent.CATEGORY_DEFAULT);
            untyped.addDataScheme(android.content.ContentResolver.SCHEME_CONTENT);
            untyped.setPriority(1);
            return new IntentFilter[]{typed, untyped};
        } catch (IntentFilter.MalformedMimeTypeException e) {
            throw new AssertionError(e);
        }
    }

    /** The InstallStart filter {@code intent} matches, or null. file:// and other schemes never do. */
    private static IntentFilter installFilter(Intent intent, String resolvedType) {
        if (intent == null || intent.getSelector() != null) return null;
        ComponentName component = intent.getComponent();
        if (component != null ? !INSTALL_START.equals(component)
                : intent.getPackage() != null && !INSTALL_START.getPackageName().equals(intent.getPackage())) {
            return null;
        }
        Uri data = intent.getData();
        if (data == null || !android.content.ContentResolver.SCHEME_CONTENT.equals(data.getScheme())) return null;
        String type = resolvedType != null ? resolvedType : intent.getType();
        for (IntentFilter filter : INSTALL_FILTERS) {
            if (filter.match(intent.getAction(), type, data.getScheme(), data, intent.getCategories(),
                    "InstallStart") >= 0) {
                return filter;
            }
        }
        return null;
    }

    static boolean isInstallRequest(Intent intent, String resolvedType) {
        return installFilter(intent, resolvedType) != null;
    }

    ActivityInfo installStartInfo() {
        ActivityInfo info = confirmationInfo();
        info.name = INSTALL_START.getClassName();
        return info;
    }

    /** PackageManager's answer for an install request: ahead of installed apps' own handlers. */
    ResolveInfo resolveInstallStart(Intent intent, String resolvedType) {
        IntentFilter filter = installFilter(intent, resolvedType);
        if (filter == null) return null;
        ResolveInfo info = new ResolveInfo();
        info.activityInfo = installStartInfo();
        info.filter = new IntentFilter(filter);
        info.priority = filter.getPriority();
        info.match = IntentFilter.MATCH_CATEGORY_TYPE;
        info.isDefault = true;
        return info;
    }

    /** AOSP InstallStart: a pre-O app, or one that declares REQUEST_INSTALL_PACKAGES. */
    private boolean installRequestEligible(ApkPackage caller) {
        return SpecialAccess.installSourceEligible(caller) || mPm.permissions().checkPermission(
                caller.packageName, android.Manifest.permission.INSTALL_PACKAGES)
                        == PackageManager.PERMISSION_GRANTED;
    }

    /**
     * Android's PackageInstaller for an install request (InstallStart, InstallStaging,
     * PackageInstallerActivity). {@code caller} is the authenticated app or the verified
     * PendingIntent creator, never a claimed package: it owns the session, so it is the
     * install's initiator and installer of record and the consent dialog names it. The
     * Activity result follows the install itself (EXTRA_RETURN_RESULT).
     */
    int startInstallIntent(Intent intent, String resolvedType, ApkPackage caller,
            ActivityTaskManagerService.InstallConfirmationVisit visit) {
        if (caller == null || installFilter(intent, resolvedType) == null) {
            return ActivityManager.START_INTENT_NOT_RESOLVED;
        }
        Uri uri = intent.getData();
        // The server can open any provider. Never read as the server what the caller could
        // not read itself (UriGrants.installRead): a server-hosted provider is read with the
        // caller's identity, an app's provider only when it is the caller's own or granted.
        UriGrants grants = mAtm == null ? null : mAtm.uriGrants();
        int readMode = grants == null ? UriGrants.INSTALL_READ_DENIED : grants.installRead(caller, uri);
        if (readMode == UriGrants.INSTALL_READ_DENIED) {
            throw new SecurityException("UID " + caller.uid() + " does not have permission to "
                    + uri.toSafeString());
        }
        boolean returnResult = intent.getBooleanExtra(Intent.EXTRA_RETURN_RESULT, false);
        visit.deferResult();
        // As for any activity: a new task returns RESULT_CANCELED to the requester at once.
        if ((intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0) visit.detachResult();
        if (!installRequestEligible(caller)) {
            SystemServer.log("install request: " + caller.packageName
                    + " needs to declare REQUEST_INSTALL_PACKAGES; RESULT_CANCELED");
            visit.deliverInstallResult(android.app.Activity.RESULT_CANCELED, null);
            return ActivityManager.START_SUCCESS;
        }
        Session session;
        try {
            session = createIntentSession(caller);
        } catch (RuntimeException e) {
            SystemServer.log("install request from " + caller.packageName + " not staged: "
                    + e.getClass().getSimpleName());
            deliverFailure(visit, returnResult, PackageManager.INSTALL_FAILED_INTERNAL_ERROR);
            return ActivityManager.START_SUCCESS;
        }
        InstallRequest request = new InstallRequest(session, uri, readMode, visit, returnResult);
        try {
            mStagingExecutor.execute(request::stage);
        } catch (RuntimeException rejected) {
            request.fail(PackageManager.INSTALL_FAILED_INTERNAL_ERROR, "Staging worker unavailable");
        }
        return ActivityManager.START_SUCCESS;
    }

    private Session createIntentSession(ApkPackage caller) {
        if (mInstaller == null) throw new UnsupportedOperationException("No persistent package installer");
        String owner = caller.packageName;
        reapStaleSessions();
        Session created;
        synchronized (mSessions) {
            if (mPm.get(owner) != caller || mPm.isRemovalPending(owner)) {
                throw new SecurityException("Installer changed or is retiring");
            }
            int count = mAbandonedReads.getOrDefault(owner, 0), abandoned = 0;
            for (int reads : mAbandonedReads.values()) abandoned += reads;
            for (Session s : mSessions.values()) if (owner.equals(s.owner)) count++;
            if (mSessions.size() + abandoned >= MAX_SESSIONS || count >= MAX_OWNER_SESSIONS) {
                throw new IllegalStateException("Too many installation sessions");
            }
            try {
                File root = new File(Device.dataDir(), "system/install-sessions");
                Files.createDirectories(root.toPath());
                File stage = Files.createTempDirectory(root.toPath(), "session-").toFile();
                int id = mIds.getAndIncrement();
                // The requester is both initiator and installer of record, as for its own
                // sessions; every install request asks the user (requestedUserAction).
                created = new Session(id, owner, caller, null, PackageInstaller.SessionParams.MODE_FULL_INSTALL,
                        -1, PackageInstaller.PACKAGE_SOURCE_UNSPECIFIED, true, true, stage, null, true);
                mSessions.put(id, created);
            } catch (IOException e) {
                throw new IllegalStateException("Installation storage failure");
            }
        }
        notify(created, c -> c.onSessionCreated(created.id));
        return created;
    }

    private AssetFileDescriptor openInstallContent(Uri uri, ApkPackage caller, int readMode,
            java.util.function.Consumer<Runnable> cancel) throws IOException {
        InstallContent content = mInstallContent;
        if (content != null && readMode == UriGrants.INSTALL_READ_AS_SERVER) return content.open(uri);
        ActivityTaskManagerService atm = mAtm;
        if (atm == null) throw new FileNotFoundException("No content provider access");
        return atm.openInstallContent(uri, caller, readMode == UriGrants.INSTALL_READ_AS_CALLER, cancel);
    }

    /** AOSP PackageManager legacy INSTALL_* codes for EXTRA_INSTALL_RESULT. */
    private static int legacyCode(int status) {
        return switch (status) {
            case PackageInstaller.STATUS_SUCCESS -> PackageManager.INSTALL_SUCCEEDED;
            case PackageInstaller.STATUS_FAILURE_STORAGE -> PackageManager.INSTALL_FAILED_INSUFFICIENT_STORAGE;
            case PackageInstaller.STATUS_FAILURE_CONFLICT -> PackageManager.INSTALL_FAILED_UPDATE_INCOMPATIBLE;
            case PackageInstaller.STATUS_FAILURE_INVALID, PackageInstaller.STATUS_FAILURE_BLOCKED ->
                    PackageManager.INSTALL_FAILED_INVALID_APK;
            default -> PackageManager.INSTALL_FAILED_INTERNAL_ERROR;
        };
    }

    private static Intent installResult(int legacy) {
        return new Intent().putExtra(EXTRA_INSTALL_RESULT, legacy);
    }

    /** A request that ended before or without an install: canceled, or its legacy failure. */
    private static void deliverFailure(ActivityTaskManagerService.InstallConfirmationVisit visit,
            boolean returnResult, int legacy) {
        visit.finish(false);
        visit.deliverInstallResult(returnResult ? android.app.Activity.RESULT_FIRST_USER
                : android.app.Activity.RESULT_CANCELED, returnResult ? installResult(legacy) : null);
    }

    /** One install request: its content staged into the caller's session, then committed. */
    private final class InstallRequest {
        final Session session;
        final Uri uri;
        final int readMode;
        final ActivityTaskManagerService.InstallConfirmationVisit visit;
        final boolean returnResult;
        final AtomicBoolean finished = new AtomicBoolean();
        volatile AssetFileDescriptor input;
        volatile ScheduledFuture<?> timeout;
        volatile Runnable cancelRead;
        /** Guarded by mSessions: the worker is inside the provider read or copy. */
        boolean reading, abandoned;

        InstallRequest(Session session, Uri uri, int readMode,
                ActivityTaskManagerService.InstallConfirmationVisit visit, boolean returnResult) {
            this.session = session; this.uri = uri; this.readMode = readMode; this.visit = visit;
            this.returnResult = returnResult;
        }

        void stage() {
            synchronized (mSessions) { reading = true; }
            timeout = mConfirmationTimer.schedule(this::timedOut, STAGING_TIMEOUT_MS, TimeUnit.MILLISECONDS);
            try {
                File apk = new File(session.stage, "base.apk");
                long copied;
                try (AssetFileDescriptor source = openInstallContent(uri, session.ownerCode, readMode,
                        cancel -> cancelRead = cancel)) {
                    if (source == null) throw new FileNotFoundException("No install content");
                    input = source;
                    if (finished.get()) return;
                    if (source.getDeclaredLength() > MAX_FILE_BYTES) {
                        throw new IOException("Install content exceeds the APK limit");
                    }
                    copied = copy(source.createInputStream(), apk);
                } finally {
                    input = null;
                    readDone();
                }
                timeout.cancel(false);
                session.commitIntent(statusReceiver(), copied, finished);
            } catch (IOException | RuntimeException e) {
                // Unreadable content, a dead provider or an expired session: the caller's
                // activity keeps working and receives the failure, never a success.
                fail(PackageManager.INSTALL_FAILED_INVALID_APK,
                        "Install content unavailable: " + e.getClass().getSimpleName() + ": " + e.getMessage());
            }
        }

        private long copy(InputStream in, File apk) throws IOException {
            long total = 0;
            try (InputStream source = in; OutputStream out = Files.newOutputStream(apk.toPath(),
                    StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE)) {
                byte[] buffer = new byte[64 * 1024];
                for (int n; (n = source.read(buffer)) != -1;) {
                    if (finished.get() || session.destroyed) throw new IOException("Install request ended");
                    total += n;
                    if (total > MAX_FILE_BYTES) throw new IOException("Install content exceeds the APK limit");
                    out.write(buffer, 0, n);
                }
            }
            return total;
        }

        private void readDone() {
            synchronized (mSessions) {
                reading = false;
                if (abandoned) {
                    abandoned = false;
                    mAbandonedReads.computeIfPresent(session.owner, (owner, n) -> n > 1 ? n - 1 : null);
                }
            }
        }

        private void timedOut() {
            AssetFileDescriptor source = input;
            Runnable cancel = cancelRead;
            if (!fail(PackageManager.INSTALL_FAILED_INVALID_APK, "Install content timed out")) return;
            synchronized (mSessions) {
                // A provider call that never returns keeps its worker and holds the owner's quota.
                if (reading && !abandoned) {
                    abandoned = true;
                    mAbandonedReads.merge(session.owner, 1, Integer::sum);
                }
            }
            // Cancel the provider's operation and close a stalled pipe, where possible.
            if (cancel != null) {
                try { cancel.run(); } catch (RuntimeException ignored) { }
            }
            if (source != null) {
                try { source.close(); } catch (IOException | RuntimeException ignored) { }
            }
        }

        /** Ends a request that never committed; false when it already ended or its install runs. */
        boolean fail(int legacy, String message) {
            synchronized (session) {
                // A committed install answers through its own status; never a second, false failure.
                if (session.committing || !finished.compareAndSet(false, true)) return false;
                session.destroy();
            }
            ScheduledFuture<?> pending = timeout;
            if (pending != null) pending.cancel(false);
            SystemServer.log("install request from " + session.owner + " failed: " + message);
            deliverFailure(visit, returnResult, legacy);
            return true;
        }

        private IntentSender statusReceiver() {
            return new IntentSender((IIntentSender) new IIntentSender.Stub() {
                @Override public void send(int code, Intent intent, String type, IBinder token,
                        IIntentReceiver finishedReceiver, String permission, Bundle options) {
                    status(intent);
                }
            });
        }

        private void status(Intent status) {
            int value = status.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
            if (value == PackageInstaller.STATUS_PENDING_USER_ACTION) {
                Intent action = status.getParcelableExtra(Intent.EXTRA_INTENT, Intent.class);
                try {
                    mStagingExecutor.execute(() -> confirm(action));
                } catch (RuntimeException busy) {
                    confirm(action); // every worker is busy: open it on this callback thread
                }
                return;
            }
            if (!finished.compareAndSet(false, true)) return;
            SystemServer.log("install request from " + session.owner + ": status " + value + " ("
                    + status.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE) + ")");
            int result;
            Intent data = null;
            if (value == PackageInstaller.STATUS_SUCCESS) {
                result = returnResult ? android.app.Activity.RESULT_OK : android.app.Activity.RESULT_CANCELED;
                if (returnResult) data = installResult(PackageManager.INSTALL_SUCCEEDED);
            } else if (value == PackageInstaller.STATUS_FAILURE_ABORTED) {
                // The user declined the install or did not allow the install source.
                result = android.app.Activity.RESULT_CANCELED;
            } else {
                result = returnResult ? android.app.Activity.RESULT_FIRST_USER : android.app.Activity.RESULT_CANCELED;
                if (returnResult) data = installResult(legacyCode(value));
            }
            visit.finish(false);
            visit.deliverInstallResult(result, data);
        }

        /** The parked confirmation, opened for the requester: settings, then Windows consent. */
        private void confirm(Intent action) {
            int started;
            try {
                ActivityTaskManagerService atm = mAtm;
                java.util.function.IntSupplier open = () -> openConfirmation(action, visit, false,
                        session.ownerCode, false);
                started = action == null ? ActivityManager.START_INTENT_NOT_RESOLVED
                        : atm == null ? open.getAsInt() : atm.underLaunchLock(open);
            } catch (RuntimeException e) {
                SystemServer.log("install request confirmation failed: " + e.getClass().getSimpleName());
                started = ActivityManager.START_CANCELED;
            }
            // Ending the session completes its parked confirmation, and so this request.
            if (started != ActivityManager.START_SUCCESS) {
                synchronized (session) { session.destroy(); }
            }
        }
    }

    int openConfirmation(Intent intent, ActivityTaskManagerService.InstallConfirmationVisit visit,
            boolean newTask, ApkPackage verifiedCreator, boolean verifiedSystemCreator) {
        int sessionId = intent.getIntExtra(PackageInstaller.EXTRA_SESSION_ID, -1);
        Bundle extras = intent.getExtras();
        IBinder token = extras == null ? null : extras.getBinder(CONFIRMATION_TOKEN);
        Session session;
        synchronized (mSessions) { session = mSessions.get(sessionId); }
        if (session == null || token == null) return ActivityManager.START_INTENT_NOT_RESOLVED;
        return session.openConfirmation(intent, token, visit, newTask, verifiedCreator, verifiedSystemCreator);
    }

    boolean hasSourceConfirmation(ApkPackage source) {
        synchronized (mSessions) {
            for (Session session : mSessions.values()) {
                if (session.ownerCode == source && session.confirmation != null) return true;
            }
            return false;
        }
    }

    private record PreparedInstall(File frozen, File canonical, String pkg, ApkPackage target,
            InstalledSplitSet inherited, Set<String> stagedNames, Set<String> stagedSplits, Set<String> removals, long version,
            // The session's restricted-permission allowlist (null: all), carried unchanged
            // through a parked confirmation so an opt-out never becomes "allow all".
            List<String> restrictedAllowlist) {}

    private static final class Confirmation {
        final IBinder token = new Binder();
        final IntentSender receiver;
        final PreparedInstall prepared;
        ScheduledFuture<?> timeout;
        boolean opened;
        ActivityTaskManagerService.InstallConfirmationVisit visit;

        Confirmation(IntentSender receiver, PreparedInstall prepared) {
            this.receiver = receiver;
            this.prepared = prepared;
        }
    }

    boolean isCallingPackage(String packageName) {
        CallerIdentity callers = mCallers;
        if (callers == null || callers.isSystem()) return false;
        try {
            return packageName.equals(callers.callerPackage());
        } catch (SecurityException unknownCaller) {
            return false;
        }
    }

    private String owner(String claimed, int userId) {
        return owner(claimed, userId, caller());
    }

    private String owner(String claimed, int userId, String actual) {
        if (userId != 0) throw new SecurityException("Only user 0 is supported");
        if (claimed == null || (!"android".equals(actual) && !actual.equals(claimed))
                || (!"android".equals(claimed) && mPm.get(claimed) == null)) {
            throw new SecurityException("Unknown or foreign installer");
        }
        return claimed;
    }
    private void reapStaleSessions() {
        List<Session> snapshot;
        synchronized (mSessions) { snapshot = new ArrayList<>(mSessions.values()); }
        // Never acquire a session lock while holding the registry lock. A commit
        // already owns a private snapshot; destruction marks it ineligible for
        // consent/publication without deleting that worker's snapshot underneath it.
        for (Session s : snapshot) {
            synchronized (s) {
                if (mPm.get(s.owner) != s.ownerCode) s.destroy();
            }
        }
    }
    @Override public int createSession(PackageInstaller.SessionParams p, String pkg, String tag, int user) {
        ApkPackage ownerCode = mPm.get(pkg);
        String actual = caller();
        String owner = owner(pkg, user, actual);
        if (mInstaller == null) throw new UnsupportedOperationException("No persistent package installer");
        if (p == null) throw new IllegalArgumentException("Missing installation parameters");
        if (p.mode != PackageInstaller.SessionParams.MODE_FULL_INSTALL
                && p.mode != PackageInstaller.SessionParams.MODE_INHERIT_EXISTING) {
            throw new IllegalArgumentException("Invalid installation mode");
        }
        if (p.isMultiPackage || p.isStaged || p.dataLoaderParams != null || p.abiOverride != null
                || p.volumeUuid != null || p.getEnableRollback()
                || (p.installFlags & 0x00020000) != 0) { // AOSP INSTALL_APEX, hidden in framework export.
            throw new UnsupportedOperationException("Only ordinary APK installs are supported");
        }
        if (p.mode == PackageInstaller.SessionParams.MODE_INHERIT_EXISTING
                && (p.installFlags & PackageManager.INSTALL_DONT_KILL_APP) != 0) {
            // Publication currently restarts an installed package. Do not accept
            // an additive install's explicit promise to keep its processes alive.
            throw new UnsupportedOperationException("Inherited installs without an app restart are unsupported");
        }
        if (p.sizeBytes < -1 || p.sizeBytes > MAX_SESSION_BYTES) {
            throw new IllegalArgumentException("Invalid installation size");
        }
        if (p.installerPackageName != null && !owner.equals(p.installerPackageName)) {
            throw new SecurityException("Installer package override is unsupported");
        }
        reapStaleSessions();
        if (ownerCode == null && !"android".equals(owner)) throw new SecurityException("Installer disappeared");
        // Client installFlags, permission grants, originating UID and USER_ACTION_NOT_REQUIRED
        // never select privileged behavior. Every caller, including Play, needs fresh consent.
        List<String> permissionAllowlist = restrictedAllowlist(p);
        Session created;
        synchronized (mSessions) {
            if (mPm.get(owner) != ownerCode || mPm.isRemovalPending(owner)) {
                throw new SecurityException("Installer changed or is retiring");
            }
            int count = 0;
            for (Session s : mSessions.values()) if (owner.equals(s.owner)) count++;
            if (mSessions.size() >= MAX_SESSIONS || count >= MAX_OWNER_SESSIONS) {
                throw new IllegalStateException("Too many installation sessions");
            }
            try {
                File root = new File(Device.dataDir(), "system/install-sessions");
                Files.createDirectories(root.toPath());
                File stage = Files.createTempDirectory(root.toPath(), "session-").toFile();
                int id = mIds.getAndIncrement();
                created = new Session(id, owner, ownerCode, p.appPackageName, p.mode, p.sizeBytes,
                        PackageInstallSource.category(p.packageSource), !"android".equals(actual),
                        p.requireUserAction == PackageInstaller.SessionParams.USER_ACTION_REQUIRED, stage,
                        permissionAllowlist, false);
                mSessions.put(id, created);
            } catch (IOException e) { throw io(); }
        }
        notify(created, c -> c.onSessionCreated(created.id));
        return created.id;
    }
    /**
     * AOSP SessionParams.setWhitelistedRestrictedPermissions: the default
     * INSTALL_ALL_WHITELIST_RESTRICTED_PERMISSIONS (null here) allowlists every requested
     * restricted permission; a session that clears it allowlists exactly its list, which
     * may be empty (pm install --restrict-permissions).
     */
    private List<String> restrictedAllowlist(PackageInstaller.SessionParams p) {
        if ((p.installFlags & PackageManager.INSTALL_ALL_WHITELIST_RESTRICTED_PERMISSIONS) != 0) return null;
        List<String> allowlist = new ArrayList<>();
        if (p.whitelistedRestrictedPermissions != null) {
            if (p.whitelistedRestrictedPermissions.size() > 1024) {
                throw new IllegalArgumentException("Invalid restricted permission allowlist");
            }
            for (String name : new ArrayList<>(p.whitelistedRestrictedPermissions)) {
                android.content.pm.PermissionInfo info = name == null ? null
                        : mPm.permissions().getPermissionInfo(name, null, 0);
                if (info != null && "android".equals(info.packageName) && info.isRestricted()
                        && !allowlist.contains(name)) allowlist.add(name);
            }
        }
        return List.copyOf(allowlist);
    }
    private Session owned(int id) {
        Session s; synchronized (mSessions) { s = mSessions.get(id); }
        if (s == null) throw new IllegalArgumentException("Unknown installation session");
        s.checkOwner(); return s;
    }
    @Override public IPackageInstallerSession openSession(int id) { return owned(id).binder; }
    @Override public void abandonSession(int id) { owned(id).abandon(); }
    @Override public void updateSessionAppIcon(int id, Bitmap icon) { owned(id); }
    @Override public void updateSessionAppLabel(int id, String label) { owned(id); }
    @Override public PackageInstaller.SessionInfo getSessionInfo(int id) {
        Session s; synchronized (mSessions) { s = mSessions.get(id); }
        if (s == null) return null; s.checkOwner(); return s.info();
    }
    @Override public ParceledListSlice<PackageInstaller.SessionInfo> getAllSessions(int user) {
        if (user != 0) throw new SecurityException("Only user 0 is supported");
        String owner = caller();
        List<PackageInstaller.SessionInfo> list = new ArrayList<>();
        List<Session> snapshot;
        synchronized (mSessions) { snapshot = new ArrayList<>(mSessions.values()); }
        for (Session s : snapshot) {
            if (s.ownerCurrent() && !s.intentStaged
                    && ("android".equals(owner) || owner.equals(s.owner))) list.add(s.info());
        }
        // Snapshot collection can race with replacement of the attached installation.
        // Validate the caller again before exposing the collected session metadata.
        caller();
        return new ParceledListSlice<>(list);
    }
    @Override public ParceledListSlice<PackageInstaller.SessionInfo> getMySessions(String pkg, int user) {
        String owner = owner(pkg, user);
        List<PackageInstaller.SessionInfo> list = new ArrayList<>();
        List<Session> snapshot;
        synchronized (mSessions) { snapshot = new ArrayList<>(mSessions.values()); }
        for (Session s : snapshot) {
            if (owner.equals(s.owner) && s.ownerCurrent() && !s.intentStaged) list.add(s.info());
        }
        owner(pkg, user);
        return new ParceledListSlice<>(list);
    }
    @Override public ParceledListSlice<PackageInstaller.SessionInfo> getStagedSessions() {
        caller(); return new ParceledListSlice<>(Collections.emptyList());
    }
    @Override public void registerCallback(IPackageInstallerCallback c, int user) {
        if (user != 0) throw new SecurityException("Only user 0 is supported");
        String provisional = mTestCaller != null ? mTestCaller.get()
                : mCallers == null ? null : mCallers.packageForPid(mCallers.callerPid());
        ApkPackage capturedCode = mPm.get(provisional);
        String pkg = caller();
        if (provisional == null ? !"android".equals(pkg) : !provisional.equals(pkg)) {
            throw new SecurityException("Callback owner changed during authentication");
        }
        if (c == null) throw new IllegalArgumentException("Missing callback");
        IBinder key = c.asBinder();
        if (key == null) throw new IllegalArgumentException("Missing callback Binder");
        synchronized (mCallbacks) {
            if (mPm.get(pkg) != capturedCode || mPm.isRemovalPending(pkg)) {
                throw new SecurityException("Callback owner changed or is retiring");
            }
            for (CallbackOwner old : new ArrayList<>(mCallbacks.values())) {
                if (mPm.get(old.pkg) != old.code) removeCallback(old);
            }
            CallbackOwner old = mCallbacks.get(key);
            if (old != null) {
                if (!old.pkg.equals(pkg)) throw new SecurityException("Foreign callback");
                return; // A new Java AIDL Proxy for the same Binder is the same registration.
            }
            if (mCallbacks.size() >= 64) throw new IllegalStateException("Too many callbacks");
            CallbackOwner entry = new CallbackOwner(pkg, capturedCode, c);
            try { key.linkToDeath(entry.death, 0); }
            catch (RemoteException e) { return; }
            mCallbacks.put(key, entry);
            if (!key.isBinderAlive()) removeCallback(entry);
        }
    }
    @Override public void unregisterCallback(IPackageInstallerCallback c) {
        String pkg = caller();
        synchronized (mCallbacks) {
            CallbackOwner owner = c == null ? null : mCallbacks.get(c.asBinder());
            if (owner != null && !"android".equals(pkg) && !pkg.equals(owner.pkg)) {
                throw new SecurityException("Foreign callback");
            }
            if (owner != null) removeCallback(owner);
        }
    }
    @Override public void setPermissionsResult(int id, boolean accepted) {
        throw new SecurityException("Only the host installation dialog can approve a session");
    }
    @Override public void installExistingPackage(String pkg, int flags, int reason, IntentSender receiver,
            int user, List<String> permissions) {
        caller();
        result(receiver, -1, pkg, PackageInstaller.STATUS_FAILURE_INCOMPATIBLE, "Additional users unsupported");
    }
    @Override public void uninstall(android.content.pm.VersionedPackage pkg, String claimed, int flags,
            IntentSender receiver, int user) {
        traceRemoval("installer", flags, user);
        int pid = mCallers == null ? -1 : mCallers.callerPid();
        ActivityTaskManagerService.ProcessRecord process = mAtm == null ? null : mAtm.callerProcess(pid);
        uninstallCaptured(pkg, claimed, flags, receiver, user, pid, process);
    }
    /** Legacy PackageManager deletion has the same host consent, version and identity policy. */
    void uninstallLegacy(String name, int version, android.content.pm.IPackageDeleteObserver observer,
            int user, int flags) {
        traceRemoval("legacy", flags, user);
        int pid = mCallers == null ? -1 : mCallers.callerPid();
        ActivityTaskManagerService.ProcessRecord process = mAtm == null ? null : mAtm.callerProcess(pid);
        // Capture the attached process before authentication, never a client-supplied owner.
        String claimed = process == null ? caller() : process.packageName;
        IntentSender receiver = new IntentSender((android.content.IIntentSender) new android.content.IIntentSender.Stub() {
            @Override public void send(int code, Intent result, String type, IBinder token,
                    android.content.IIntentReceiver finished, String permission, android.os.Bundle options)
                    throws RemoteException {
                if (observer != null) observer.packageDeleted(name,
                        result.getIntExtra(PackageInstaller.EXTRA_LEGACY_STATUS, -1));
            }
        });
        uninstallCaptured(new android.content.pm.VersionedPackage(name, version), claimed, flags,
                receiver, user, pid, process);
    }
    private static void traceRemoval(String route, int flags, int user) {
        if ("1".equals(System.getenv("GESHER_TRACE_INSTALL_SESSION"))
                && TRACE_REMOVALS.getAndIncrement() < 16) {
            SystemServer.log("package removal route=" + route + " flags=" + flags + " user=" + user);
        }
    }
    private void uninstallCaptured(android.content.pm.VersionedPackage pkg, String claimed, int flags,
            IntentSender receiver, int user, int pid, ActivityTaskManagerService.ProcessRecord capturedProcess) {
        ApkPackage ownerCode = mPm.get(claimed);
        String owner = owner(claimed, user);
        if (pkg == null || receiver == null || pkg.getPackageName() == null || pkg.getLongVersionCode() < -1) {
            throw new IllegalArgumentException("A package, version and result receiver are required");
        }
        String name = pkg.getPackageName();
        if (flags != 0 || mInstaller == null) {
            uninstallResult(receiver, name, PackageInstaller.STATUS_FAILURE_BLOCKED,
                    "Only complete ordinary APK removal is supported", -1); return;
        }
        ApkPackage target = mPm.get(name);
        if (!mInstaller.ordinaryInstalled(target)) {
            uninstallResult(receiver, name, PackageInstaller.STATUS_FAILURE_BLOCKED,
                    "System, addon or unknown package cannot be removed", -1); return;
        }
        if (pkg.getLongVersionCode() != -1 && pkg.getLongVersionCode() != target.versionCode()) {
            uninstallResult(receiver, name, PackageInstaller.STATUS_FAILURE_CONFLICT,
                    "Package version changed", -1); return;
        }
        final boolean system = mTestCaller != null || mCallers.isSystem();
        final ActivityTaskManagerService.ProcessRecord process = system ? null : capturedProcess;
        boolean pending;
        synchronized (mPendingRemovals) {
            int count = 0;
            for (String pendingOwner : mPendingRemovals.values()) if (owner.equals(pendingOwner)) count++;
            pending = mPendingRemovals.containsKey(name) || count >= MAX_OWNER_SESSIONS
                    || mPendingRemovals.size() >= MAX_SESSIONS;
            if (!pending) mPendingRemovals.put(name, owner);
        }
        if (pending) {
            uninstallResult(receiver, name, PackageInstaller.STATUS_FAILURE_BLOCKED,
                    "A removal is pending or the request limit was reached", -1); return;
        }
        try {
            mExecutor.execute(() -> remove(owner, ownerCode, target, receiver, pid, system, process));
        } catch (RuntimeException unavailable) {
            synchronized (mPendingRemovals) { mPendingRemovals.remove(name); }
            uninstallResult(receiver, name, PackageInstaller.STATUS_FAILURE,
                    "Removal worker unavailable", -1);
        }
    }

    private boolean removalCallerCurrent(String owner, ApkPackage code, int pid, boolean system,
            ActivityTaskManagerService.ProcessRecord process) {
        return mPm.get(owner) == code && (system || process != null
                && mAtm.callerProcess(pid) == process && !process.exiting
                && owner.equals(mCallers.packageForPid(pid)));
    }
    private void remove(String owner, ApkPackage ownerCode, ApkPackage target, IntentSender receiver,
            int pid, boolean system, ActivityTaskManagerService.ProcessRecord process) {
        String name = target.packageName;
        int status = PackageInstaller.STATUS_FAILURE_ABORTED, legacy = -5;
        String message = "Removal not approved";
        try {
            if (!removalCallerCurrent(owner, ownerCode, pid, system, process) || mPm.get(name) != target) {
                throw new SecurityException("Removal caller or target changed");
            }
            // Gesher extension: any authenticated app may ask the host for this one
            // removal. Neither a manifest claim nor a flag grants DELETE_PACKAGES,
            // and even a privileged caller cannot bypass this fresh default-No dialog.
            if (!mUninstallConsent.allow(owner, name, target.versionCode())) return;
            Runnable retireShell;
            synchronized (mInstaller) {
                if (!removalCallerCurrent(owner, ownerCode, pid, system, process) || mPm.get(name) != target
                        || !mInstaller.ordinaryInstalled(target)) {
                    throw new SecurityException("Removal caller or target changed");
                }
                retireShell = shellRemoval(name);
                if (!mInstaller.uninstall(name)) throw new IllegalStateException("Package was not removed");
            }
            shellStep(name, retireShell);
            status = PackageInstaller.STATUS_SUCCESS; legacy = 1; message = "Removed";
        } catch (SecurityException changed) {
            status = PackageInstaller.STATUS_FAILURE_BLOCKED; legacy = -1;
            message = "Removal identity or target changed";
        } catch (IOException storage) {
            status = PackageInstaller.STATUS_FAILURE_STORAGE; legacy = -1;
            message = "Removal storage failure";
        } catch (RuntimeException failed) {
            status = PackageInstaller.STATUS_FAILURE; legacy = -1;
            message = "Removal failed: " + failed.getClass().getSimpleName();
        } finally {
            synchronized (mPendingRemovals) { mPendingRemovals.remove(name); }
            uninstallResult(receiver, name, status, message, legacy);
        }
    }
    private static void uninstallResult(IntentSender receiver, String name, int status, String message, int legacy) {
        Intent result = new Intent().putExtra(PackageInstaller.EXTRA_PACKAGE_NAME, name)
                .putExtra(PackageInstaller.EXTRA_STATUS, status)
                .putExtra(PackageInstaller.EXTRA_STATUS_MESSAGE, message)
                .putExtra(PackageInstaller.EXTRA_LEGACY_STATUS, legacy);
        try { receiver.getTarget().send(0, result, null, null, null, null, null); }
        catch (RemoteException | RuntimeException failed) {
            SystemServer.log("package removal result unavailable: " + failed.getClass().getSimpleName());
        }
    }
    private final class CallbackOwner {
        final String pkg;
        final ApkPackage code;
        final IPackageInstallerCallback callback;
        final IBinder binder;
        final IBinder.DeathRecipient death = () -> removeCallback(this);
        CallbackOwner(String pkg, ApkPackage code, IPackageInstallerCallback callback) {
            this.pkg = pkg; this.code = code; this.callback = callback; binder = callback.asBinder();
        }
    }
    private void removeCallback(CallbackOwner entry) {
        synchronized (mCallbacks) {
            if (mCallbacks.get(entry.binder) != entry) return;
            mCallbacks.remove(entry.binder);
            try { entry.binder.unlinkToDeath(entry.death, 0); }
            catch (RuntimeException ignored) { } // A dead Binder already discarded its recipients.
        }
    }
    private interface Callback { void send(IPackageInstallerCallback callback) throws RemoteException; }
    private void notify(Session s, Callback action) {
        Map<IBinder, CallbackOwner> list;
        synchronized (mCallbacks) { list = new HashMap<>(mCallbacks); }
        // Never invoke an app's Binder while holding a session or registry lock.
        mCallbackExecutor.execute(() -> {
            for (Map.Entry<IBinder, CallbackOwner> e : list.entrySet()) {
                CallbackOwner owner = e.getValue();
                if (mPm.get(owner.pkg) != owner.code) {
                    removeCallback(owner);
                    continue;
                }
                if (!"android".equals(owner.pkg) && (s.intentStaged || !s.owner.equals(owner.pkg))) continue;
                try { action.send(owner.callback); }
                catch (RemoteException | RuntimeException ignored) {
                    removeCallback(owner);
                }
            }
        });
    }
    private static void result(IntentSender receiver, int id, String pkg, int status, String message) {
        result(receiver, id, pkg, status, message, null);
    }

    private static void result(IntentSender receiver, int id, String pkg, int status, String message,
            Intent continuation) {
        if (receiver == null) return;
        Intent intent = new Intent().putExtra(PackageInstaller.EXTRA_SESSION_ID, id)
                .putExtra(PackageInstaller.EXTRA_STATUS, status)
                .putExtra(PackageInstaller.EXTRA_STATUS_MESSAGE, message);
        if (pkg != null) intent.putExtra(PackageInstaller.EXTRA_PACKAGE_NAME, pkg);
        if (continuation != null) intent.putExtra(Intent.EXTRA_INTENT, continuation);
        try { receiver.getTarget().send(0, intent, null, null, null, null, null); }
        catch (RemoteException | RuntimeException e) {
            SystemServer.log("package install result unavailable: " + e.getClass().getSimpleName());
        }
    }
    private static boolean removalMarker(String name) {
        return name.toLowerCase(Locale.ROOT).endsWith(REMOVED_SUFFIX);
    }
    private static void traceWriteFailure(IOException failure) {
        if (!"1".equals(System.getenv("GESHER_TRACE_INSTALL_SESSION"))
                || TRACE_WRITE_FAILURES.getAndIncrement() >= 16) return;
        // Class/method and numeric errno only: never include the exception's
        // message, caller filename, APK contents or a private path.
        StackTraceElement[] stack = failure.getStackTrace();
        String operation = stack.length == 0 ? "unknown"
                : stack[0].getClassName() + "." + stack[0].getMethodName();
        Throwable cause = failure;
        for (int i = 0; i < 4 && cause.getCause() != null; ++i) cause = cause.getCause();
        int errno = cause instanceof android.system.ErrnoException
                ? ((android.system.ErrnoException) cause).errno : 0;
        SystemServer.log("package-install-write-failure type=" + failure.getClass().getSimpleName()
                + " operation=" + operation + " cause=" + cause.getClass().getSimpleName()
                + " errno=" + errno + " writer-limit="
                + "Too many installation writers".equals(failure.getMessage()));
    }

    private static ServiceSpecificException io() {
        return new ServiceSpecificException(android.system.OsConstants.EIO, "Installation I/O failure");
    }
    private static void clean(File directory) {
        // walkFileTree does not follow symbolic links, unlike File.isDirectory.
        // Every argument is a service-generated direct child of install-sessions.
        Path root = new File(Device.dataDir(), "system/install-sessions").toPath().toAbsolutePath().normalize();
        Path path = directory.toPath().toAbsolutePath().normalize();
        if (!root.equals(path.getParent())) throw new SecurityException("Invalid session cleanup path");
        try {
            Files.walkFileTree(path, new SimpleFileVisitor<Path>() {
                @Override public FileVisitResult visitFile(Path file, BasicFileAttributes attrs) throws IOException {
                    Files.delete(file); return FileVisitResult.CONTINUE;
                }
                @Override public FileVisitResult postVisitDirectory(Path dir, IOException failure) throws IOException {
                    if (failure != null) throw failure;
                    Files.delete(dir); return FileVisitResult.CONTINUE;
                }
            });
        } catch (IOException e) {
            SystemServer.log("package session cleanup deferred: " + e.getClass().getSimpleName());
        }
    }

    public final class Session extends IPackageInstallerSession.Default {
        final int id, mode;
        final String owner, expectedPackage;
        final ApkPackage ownerCode;
        final long expectedSize, created = System.currentTimeMillis();
        final int packageSource;
        final boolean hasApplicationInitiator;
        final boolean requestedUserAction;
        /** Staged by the system from an install request (startInstallIntent), not an app's session. */
        final boolean intentStaged;
        final File stage;
        final List<String> restrictedAllowlist; // null: all requested restricted permissions
        final IPackageInstallerSession binder;
        final Map<String, InstallFileBridge> writes = new HashMap<>();
        final Map<String, InstallSessionMetadata.Digests> checksums = new HashMap<>();
        int tracedWrites;
        boolean sealed, committing, writeFailed;
        volatile boolean destroyed;
        private volatile Confirmation confirmation;
        float progress;
        long bytes;
        Session(int id, String owner, ApkPackage code, String pkg, int mode, long size, int packageSource,
                boolean hasApplicationInitiator, boolean requestedUserAction, File stage,
                List<String> restrictedAllowlist, boolean intentStaged) {
            this.id = id; this.owner = owner; ownerCode = code; expectedPackage = pkg;
            this.restrictedAllowlist = restrictedAllowlist;
            this.mode = mode; expectedSize = size;
            this.packageSource = packageSource;
            this.hasApplicationInitiator = hasApplicationInitiator;
            this.requestedUserAction = requestedUserAction;
            this.intentStaged = intentStaged;
            this.stage = stage;
            binder = StandIn.of(IPackageInstallerSession.class, this).asInterface();
        }
        void checkOwner() {
            // The system installer's session for an install request is not the app's to use.
            if (intentStaged) throw new SecurityException("Session belongs to the system package installer");
            String actual = caller();
            if (!"android".equals(actual) && !owner.equals(actual)) throw new SecurityException("Foreign session");
            if (mPm.get(owner) != ownerCode) throw new SecurityException("Installer code changed");
            if (destroyed) throw new IllegalStateException("Installation session closed");
        }
        void writable() { checkOwner(); if (sealed) throw new IllegalStateException("Session sealed"); }
        File file(String name) {
            InstallSessionMetadata.validName(name);
            String[] names = stage.list();
            if (names != null) for (String existing : names) {
                if (existing.equalsIgnoreCase(name) && !existing.equals(name)) {
                    throw new IllegalArgumentException("Installation filename aliases another file");
                }
            }
            return new File(stage, name);
        }
        private void traceWrite(String name) {
            if ("1".equals(System.getenv("GESHER_TRACE_INSTALL_SESSION")) && tracedWrites++ < 16
                    && TRACE_WRITES.getAndIncrement() < 256) {
                // The opt-in diagnostic never includes raw filenames, paths or app data.
                SystemServer.log("package-install-write category=" + InstallSessionMetadata.category(name));
            }
        }
        synchronized PackageInstaller.SessionInfo info() {
            PackageInstaller.SessionInfo i = new PackageInstaller.SessionInfo();
            i.sessionId = id; i.userId = 0; i.installerPackageName = owner;
            i.installerUid = ownerCode == null ? android.os.Process.SYSTEM_UID : ownerCode.uid();
            i.mode = mode; i.progress = progress;
            i.sealed = sealed; i.active = !writes.isEmpty() || committing;
            i.sizeBytes = expectedSize; i.appPackageName = expectedPackage;
            i.packageSource = packageSource;
            i.requireUserAction = PackageInstaller.SessionParams.USER_ACTION_REQUIRED;
            if (restrictedAllowlist == null) {
                i.installFlags |= PackageManager.INSTALL_ALL_WHITELIST_RESTRICTED_PERMISSIONS;
            } else {
                i.whitelistedRestrictedPermissions = new ArrayList<>(restrictedAllowlist);
            }
            i.createdMillis = created; i.updatedMillis = created; return i;
        }
        @Override public synchronized void setClientProgress(float value) {
            writable(); if (!Float.isFinite(value)) throw new IllegalArgumentException("Invalid progress");
            progress = Math.max(0, Math.min(1, value));
            PackageInstallerService.this.notify(this, c -> c.onSessionProgressChanged(id, progress));
        }
        @Override public synchronized void addClientProgress(float value) { setClientProgress(progress + value); }
        @Override public synchronized String[] getNames() {
            checkOwner(); String[] names = stage.list();
            if (names != null) Arrays.sort(names);
            return names == null ? new String[0] : names;
        }
        @Override public synchronized ParcelFileDescriptor openWrite(String name, long offset, long length) {
            writable(); traceWrite(name); File file = file(name);
            if (InstallSessionMetadata.auxiliary(name) || removalMarker(name)) {
                throw new IllegalArgumentException("Use the dedicated session API");
            }
            if (name.endsWith(".idsig")) {
                throw new UnsupportedOperationException("V4 filesystem verification sidecars unsupported");
            }
            return openWriter(file, offset, length, name.endsWith(".dm") ? MAX_DEX_METADATA_BYTES : MAX_FILE_BYTES);
        }
        private ParcelFileDescriptor openWriter(File file, long offset, long length, long limit) {
            String name = file.getName();
            if (offset < 0 || offset > file.length() || length < -1 || length > limit
                    || writes.containsKey(name) || (!file.exists() && getNames().length >= MAX_FILES)) {
                throw new IllegalArgumentException("Invalid write range or active writer");
            }
            if (PackageInstaller.ENABLE_REVOCABLE_FD) {
                throw new UnsupportedOperationException("Revocable installation descriptors unsupported");
            }
            try {
                InstallFileBridge bridge = new InstallFileBridge(file, offset, limit,
                        (growth) -> {
                            synchronized (Session.this) {
                                if (destroyed || growth > MAX_SESSION_BYTES - bytes) {
                                    throw new IOException("Session size or lifetime exceeded");
                                }
                                bytes += growth;
                            }
                        }, (complete) -> {
                            boolean retryCleanup;
                            synchronized (Session.this) {
                                writes.remove(name);
                                if (!complete && !destroyed) writeFailed = true;
                                retryCleanup = destroyed;
                            }
                            if (retryCleanup) clean(stage);
                        }, mTransport);
                writes.put(name, bridge); bridge.start(); return bridge.client();
            } catch (IOException e) { traceWriteFailure(e); throw io(); }
        }
        @Override public synchronized ParcelFileDescriptor openRead(String name) {
            checkOwner(); if (writes.containsKey(name)) throw new IllegalStateException("APK write active");
            try { return ParcelFileDescriptor.open(file(name), ParcelFileDescriptor.MODE_READ_ONLY); }
            catch (IOException e) { throw io(); }
        }
        @Override public void write(String name, long offset, long length, ParcelFileDescriptor input) {
            throw new UnsupportedOperationException("Use bounded openWrite stream");
        }
        @Override public synchronized void close() { checkOwner(); }
        @Override public synchronized void seal() {
            writable();
            if (!writes.isEmpty() || writeFailed) throw new IllegalStateException("APK writes incomplete");
            sealed = true;
        }
        @Override public synchronized void commit(IntentSender receiver, boolean transferred) {
            checkOwner();
            if (receiver == null) throw new IllegalArgumentException("Missing status receiver");
            if (transferred || committing || !writes.isEmpty() || writeFailed) {
                throw new IllegalStateException("Session cannot be committed");
            }
            sealed = true; committing = true;
            try { mExecutor.execute(() -> install(receiver)); }
            catch (RuntimeException e) { committing = false; throw e; }
        }
        /** Commits an install request's staged content (InstallRequest), unless it already ended. */
        synchronized void commitIntent(IntentSender receiver, long size, AtomicBoolean ended) {
            if (!intentStaged || destroyed || committing || !writes.isEmpty() || ended.get()) {
                throw new IllegalStateException("Session cannot be committed");
            }
            if (!ownerCurrent()) throw new SecurityException("Installer changed");
            bytes = size; sealed = true; committing = true;
            try { mExecutor.execute(() -> install(receiver)); }
            catch (RuntimeException e) { committing = false; throw e; }
        }
        private boolean inheritsExisting() {
            return mode == PackageInstaller.SessionParams.MODE_INHERIT_EXISTING;
        }

        private void install(IntentSender receiver) {
            int status = PackageInstaller.STATUS_FAILURE_INVALID;
            String pkg = expectedPackage, message = "Invalid APK set";
            File frozen = null;
            boolean handedOff = false;
            try {
                frozen = Files.createTempDirectory(stage.toPath().getParent(), "commit-").toFile();
                File snapshots = new File(frozen, "snapshots");
                Files.createDirectory(snapshots.toPath());
                File[] all = stage.listFiles();
                Map<String, File> sidecars = new HashMap<>();
                List<File> files = new ArrayList<>();
                Set<String> removals = new LinkedHashSet<>();
                if (all != null) for (File source : all) {
                    if (removalMarker(source.getName())) {
                        removals.add(source.getName().substring(0,
                                source.getName().length() - REMOVED_SUFFIX.length()));
                        continue;
                    }
                    File snapshot = new File(snapshots, source.getName());
                    Files.copy(source.toPath(), snapshot.toPath());
                    if (source.getName().equals(InstallSessionMetadata.APP_METADATA)) {
                        InstallSessionMetadata.validateMetadata(snapshot);
                    } else if (source.getName().endsWith(".dm")) {
                        sidecars.put(source.getName(), snapshot);
                    } else if (source.getName().endsWith(".idsig")
                            || InstallSessionMetadata.auxiliary(source.getName())) {
                        throw new IllegalArgumentException("Unsupported staged sidecar");
                    } else files.add(snapshot); // APK names are arbitrary; parse the actual bytes.
                }
                if (files.isEmpty() && (removals.isEmpty()
                        || new File(snapshots, InstallSessionMetadata.APP_METADATA).exists())) {
                    throw new IllegalArgumentException("Empty APK set");
                }
                ApkLite first = null;
                Signature[] signers = null;
                Map<File, ApkLite> parsedFiles = new LinkedHashMap<>();
                Map<String, ApkLite> stagedSplits = new LinkedHashMap<>();
                Set<String> canonicalNames = new HashSet<>();
                for (File snapshot : files) {
                    ParseResult<ApkLite> parsed = ApkLiteParseUtils.parseApkLite(
                            ParseTypeImpl.forParsingWithoutPlatformCompat(), snapshot, 0);
                    if (parsed.isError()) throw new IllegalArgumentException("Invalid manifest");
                    ApkLite lite = parsed.getResult();
                    parsedFiles.put(snapshot, lite);
                    Signature[] current = ApkPackage.verifySignatures(snapshot.getPath());
                    if (current == null) {
                        if (inheritsExisting()) throw InstalledSplitSet.invalid("Staged APK could not be verified");
                        throw new SecurityException("Store installs must be signed");
                    }
                    if (first == null) { first = lite; signers = current; }
                    else if (!first.getPackageName().equals(lite.getPackageName())
                            || first.getLongVersionCode() != lite.getLongVersionCode()
                            || !Arrays.equals(signers, current)) {
                        if (inheritsExisting()) throw InstalledSplitSet.invalid("Staged APKs are inconsistent");
                        throw new SecurityException("Mismatched APK set");
                    }
                    String split = lite.getSplitName();
                    if (!canonicalNames.add(InstalledSplitSet.apkName(split).toLowerCase(Locale.ROOT))) {
                        throw new IllegalArgumentException("Duplicate base or split name");
                    }
                    stagedSplits.put(split, lite);
                }
                if (!inheritsExisting() && !stagedSplits.containsKey(null)) {
                    throw new IllegalArgumentException("Missing base APK");
                }
                // Keep canonical inputs outside the installer-named snapshot directory.
                // The unique private path also bypasses the mutable-source cache.
                File canonical = new File(frozen, "apks"); Files.createDirectory(canonical.toPath());
                Set<String> consumedChecksums = new HashSet<>();
                for (Map.Entry<File, ApkLite> entry : parsedFiles.entrySet()) {
                    File source = entry.getKey(); ApkLite lite = entry.getValue();
                    String name = InstalledSplitSet.apkName(lite.getSplitName());
                    File dm = sidecars.remove(InstallSessionMetadata.dexName(source.getName()));
                    if (dm != null) {
                        ParseResult<?> valid = android.content.pm.dex.DexMetadataHelper.validateDexMetadataFile(
                                ParseTypeImpl.forParsingWithoutPlatformCompat(), dm.getPath(), lite.getPackageName(),
                                lite.getLongVersionCode());
                        if (valid.isError()) throw new IllegalArgumentException("Invalid dex metadata");
                        Files.move(dm.toPath(), new File(canonical, InstallSessionMetadata.dexName(name)).toPath());
                    }
                    InstallSessionMetadata.Digests digests = checksums.get(source.getName());
                    if (digests != null) {
                        digests.store(canonical, name); consumedChecksums.add(source.getName());
                    }
                    Files.move(source.toPath(), new File(canonical, name).toPath());
                }
                if (!sidecars.isEmpty()) throw new IllegalArgumentException("Dex metadata has no APK");
                if (consumedChecksums.size() != checksums.size()) throw new IllegalArgumentException("Checksums have no APK");
                File appMetadata = new File(snapshots, InstallSessionMetadata.APP_METADATA);
                if (appMetadata.isFile()) Files.move(appMetadata.toPath(),
                        new File(canonical, InstallSessionMetadata.APP_METADATA).toPath());
                if (first != null) pkg = first.getPackageName();
                if (expectedPackage != null && !expectedPackage.equals(pkg)) {
                    if (inheritsExisting()) throw InstalledSplitSet.invalid("Specified package differs from staged APKs");
                    throw new SecurityException("Wrong package");
                }
                ApkPackage targetCode;
                InstalledSplitSet installedSplits = null;
                long version;
                synchronized (mInstaller) {
                    if (!ownerCurrent()) throw new SecurityException("Installer changed");
                    // Android 16 resolves inherit sessions against the package specified in
                    // SessionParams. A manifest-derived name alone does not authorize inheritance.
                    if (inheritsExisting() && (expectedPackage == null || expectedPackage.isEmpty())) {
                        throw InstalledSplitSet.invalid("An installed package must be specified for split inheritance");
                    }
                    targetCode = mPm.get(pkg);
                    if (inheritsExisting() || !removals.isEmpty()) {
                        if (!mInstaller.ordinaryInstalled(targetCode)) {
                            throw InstalledSplitSet.invalid("Missing ordinary installed base package");
                        }
                        installedSplits = new InstalledSplitSet(targetCode, removals);
                        if (inheritsExisting()) installedSplits.validate(stagedSplits, signers);
                    }
                    version = first == null ? targetCode.versionCode() : first.getLongVersionCode();
                }
                PreparedInstall prepared = new PreparedInstall(frozen, canonical, pkg, targetCode,
                        installedSplits, canonicalNames, stagedSplits.keySet(), removals, version,
                        restrictedAllowlist);
                int source = installSourceMode();
                if (source != AppOpsManager.MODE_ALLOWED && source != AppOpsManager.MODE_DEFAULT
                        && source != AppOpsManager.MODE_ERRORED) {
                    throw new SecurityException("This package is not an eligible install source");
                }
                if (source == AppOpsManager.MODE_ALLOWED && trustedInstallSource() && !requestedUserAction) {
                    handedOff = true;
                    publish(prepared, receiver, null);
                } else {
                    parkConfirmation(prepared, receiver);
                    handedOff = true;
                }
            } catch (SecurityException e) {
                status = PackageInstaller.STATUS_FAILURE_BLOCKED; message = "Package identity or consent changed";
                SystemServer.log("package install blocked for " + owner + ": " + e.getMessage());
            } catch (PackageParserException e) {
                // Validation failures retain Android's public status category; a
                // missing required split is incompatible, not a storage failure.
                status = android.content.pm.PackageManager.installStatusToPublicStatus(e.error);
                message = e.getMessage();
            } catch (IOException e) {
                status = PackageInstaller.STATUS_FAILURE_STORAGE; message = "Installation storage failure";
            } catch (Exception e) {
                status = PackageInstaller.STATUS_FAILURE_INVALID; message = "Installation failed: " + e.getClass().getSimpleName();
            } finally {
                if (!handedOff) complete(receiver, pkg, status, message, frozen);
            }
        }

        /** A host or a genuine installer permission is separate from unknown-source access. */
        private boolean trustedInstallSource() {
            return "android".equals(owner) || mPm.permissions().checkPermission(owner,
                    android.Manifest.permission.INSTALL_PACKAGES) == PackageManager.PERMISSION_GRANTED;
        }

        private int installSourceMode() {
            if (destroyed || mPm.get(owner) != ownerCode || mPm.isRemovalPending(owner)) {
                return AppOpsManager.MODE_IGNORED;
            }
            if (trustedInstallSource()) return AppOpsManager.MODE_ALLOWED;
            if (ownerCode == null || !SpecialAccess.installSourceEligible(ownerCode)) {
                return AppOpsManager.MODE_IGNORED;
            }
            return mPm.appOps().checkRawMode(AppOpsManager.OP_REQUEST_INSTALL_PACKAGES,
                    ownerCode.uid(), owner);
        }

        private void parkConfirmation(PreparedInstall prepared, IntentSender receiver) {
            Confirmation pending = new Confirmation(receiver, prepared);
            Bundle extras = new Bundle();
            extras.putBinder(CONFIRMATION_TOKEN, pending.token);
            Intent action = new Intent(PackageInstaller.ACTION_CONFIRM_INSTALL)
                    .setComponent(CONFIRM_ACTIVITY)
                    .putExtra(PackageInstaller.EXTRA_SESSION_ID, id)
                    .putExtras(extras);
            synchronized (this) {
                if (!ownerCurrent()) throw new SecurityException("Installer changed");
                confirmation = pending;
                pending.timeout = mConfirmationTimer.schedule(
                        () -> finishConfirmation(pending, false, true),
                        SettingsResults.TIMEOUT_MS, TimeUnit.MILLISECONDS);
                // Publish before any terminal status on the same callback queue, including
                // removal of the installer immediately after it committed this session.
                mCallbackExecutor.execute(() -> result(receiver, id, prepared.pkg,
                        PackageInstaller.STATUS_PENDING_USER_ACTION,
                        "The user must confirm this installation", action));
            }
        }

        private int openConfirmation(Intent intent, IBinder token,
                ActivityTaskManagerService.InstallConfirmationVisit visit, boolean newTask,
                ApkPackage verifiedCreator, boolean verifiedSystemCreator) {
            // A verified Activity PendingIntent acts as its installed creator, not the
            // process that triggered it. A direct start authenticates its Binder caller.
            boolean ownsAction = verifiedSystemCreator ? "android".equals(owner)
                    : verifiedCreator != null ? ownerCode == verifiedCreator : owner.equals(caller());
            if (!ownsAction) throw new SecurityException("Foreign install confirmation");
            Confirmation pending;
            synchronized (this) {
                pending = confirmation;
                if (!ownerCurrent() || pending == null || !pending.token.equals(token)) {
                    return ActivityManager.START_INTENT_NOT_RESOLVED;
                }
                if (pending.opened) return ActivityManager.START_CANCELED;
                pending.visit = visit;
                pending.opened = true;
                pending.timeout.cancel(false);
            }
            boolean open = false;
            try {
                if (newTask) visit.detachResult();
                int mode = installSourceMode();
                if (mode == AppOpsManager.MODE_ALLOWED) {
                    pending.visit.cover(intent);
                    finishConfirmation(pending, true, false);
                    return ActivityManager.START_SUCCESS;
                }
                open = (mode == AppOpsManager.MODE_DEFAULT || mode == AppOpsManager.MODE_ERRORED)
                        && mAtm.openInstallSourceSettings(owner, intent, pending.visit,
                            closed -> finishConfirmation(pending,
                                    closed && installSourceMode() == AppOpsManager.MODE_ALLOWED,
                                    false));
                // A genuine action started even if its host UI could not continue. Finish
                // its Activity and the install separately, both as cancelled.
                return ActivityManager.START_SUCCESS;
            } finally {
                if (!open) finishConfirmation(pending, false, false);
            }
        }

        private void finishConfirmation(Confirmation pending, boolean allowed, boolean onlyUnopened) {
            synchronized (this) {
                if (confirmation != pending || (onlyUnopened && pending.opened)) return;
                confirmation = null;
                pending.timeout.cancel(false);
            }
            mCallbackExecutor.execute(() -> {
                if (!allowed) {
                    if (pending.visit != null) pending.visit.finish(false);
                    complete(pending.receiver, pending.prepared.pkg,
                            PackageInstaller.STATUS_FAILURE_ABORTED,
                            "Install source access was not approved", pending.prepared.frozen);
                    return;
                }
                try {
                    mExecutor.execute(() -> publish(pending.prepared, pending.receiver, pending.visit));
                } catch (RuntimeException rejected) {
                    if (pending.visit != null) pending.visit.finish(false);
                    complete(pending.receiver, pending.prepared.pkg,
                            PackageInstaller.STATUS_FAILURE_ABORTED,
                            "Install confirmation could not continue", pending.prepared.frozen);
                }
            });
        }

        private void publish(PreparedInstall prepared, IntentSender receiver,
                ActivityTaskManagerService.InstallConfirmationVisit visit) {
            int status = PackageInstaller.STATUS_FAILURE_ABORTED;
            String message = "Installation not approved";
            try {
                verifyInstallSource();
                if (!mConsent.allow(owner, prepared.pkg, prepared.version)) return;
                verifyInstallSource();
                // Confirming the user's Activity is distinct from the later install status.
                if (visit != null) visit.finish(true);
                String[] installed;
                synchronized (mInstaller) {
                    verifyInstallSource();
                    if (!ownerCurrent() || mPm.get(prepared.pkg) != prepared.target) {
                        throw new SecurityException("Package code changed");
                    }
                    if (inheritsExisting()) {
                        prepared.inherited.materialize(prepared.canonical, prepared.stagedNames,
                                prepared.stagedSplits, prepared.removals);
                    }
                    installed = mInstaller.install(new File(prepared.canonical, "base.apk").getPath(),
                            new InstallSessionMetadata(prepared.canonical), PackageInstallSource.fromSession(
                                    hasApplicationInitiator ? ownerCode : null, packageSource),
                            prepared.restrictedAllowlist, this::verifyInstallSource);
                    if (!prepared.pkg.equals(installed[0]) || mPm.get(prepared.pkg) == null) {
                        throw new IllegalStateException("Not published");
                    }
                }
                shellStep(installed[0], () -> mShell.installed(installed[0], installed[2],
                        !"unchanged".equals(installed[1])));
                status = PackageInstaller.STATUS_SUCCESS;
                message = "Installed";
            } catch (SecurityException e) {
                status = PackageInstaller.STATUS_FAILURE_BLOCKED;
                message = "Package identity or consent changed";
            } catch (PackageParserException e) {
                status = android.content.pm.PackageManager.installStatusToPublicStatus(e.error);
                message = e.getMessage();
            } catch (IOException e) {
                status = PackageInstaller.STATUS_FAILURE_STORAGE;
                message = "Installation storage failure";
            } catch (Exception e) {
                status = PackageInstaller.STATUS_FAILURE_INVALID;
                message = "Installation failed: " + e.getClass().getSimpleName();
            } finally {
                if (visit != null) visit.finish(false);
                complete(receiver, prepared.pkg, status, message, prepared.frozen);
            }
        }

        private void verifyInstallSource() {
            if (installSourceMode() != AppOpsManager.MODE_ALLOWED) {
                throw new SecurityException("Install source is no longer authorized");
            }
        }

        private void complete(IntentSender receiver, String pkg, int status, String message, File frozen) {
            boolean success = status == PackageInstaller.STATUS_SUCCESS;
            result(receiver, id, pkg, status, message);
            PackageInstallerService.this.notify(this, c -> c.onSessionFinished(id, success));
            if (frozen != null) clean(frozen);
            destroy();
        }

        synchronized boolean ownerCurrent() { return !destroyed && mPm.get(owner) == ownerCode; }
        @Override public synchronized void abandon() {
            checkOwner(); if (committing) throw new IllegalStateException("Commit active");
            destroy(); PackageInstallerService.this.notify(this, c -> c.onSessionFinished(id, false));
        }
        synchronized void destroy() {
            destroyed = true;
            Confirmation retired = confirmation;
            confirmation = null;
            if (retired != null) {
                retired.timeout.cancel(false);
                mCallbackExecutor.execute(() -> {
                    if (retired.visit != null) retired.visit.finish(false);
                    complete(retired.receiver, retired.prepared.pkg,
                            PackageInstaller.STATUS_FAILURE_BLOCKED,
                            "Install source retired", retired.prepared.frozen);
                });
            }
            for (InstallFileBridge bridge : new ArrayList<>(writes.values())) bridge.forceClose();
            synchronized (mSessions) { mSessions.remove(id); }
            clean(stage);
        }
        @Override public synchronized boolean isMultiPackage() { checkOwner(); return false; }
        @Override public synchronized boolean isStaged() { checkOwner(); return false; }
        @Override public synchronized int getInstallFlags() {
            checkOwner();
            return restrictedAllowlist == null ? PackageManager.INSTALL_ALL_WHITELIST_RESTRICTED_PERMISSIONS : 0;
        }
        @Override public synchronized int[] getChildSessionIds() { checkOwner(); return new int[0]; }
        @Override public synchronized int getParentSessionId() { checkOwner(); return -1; }
        @Override public void transfer(String pkg) { throw new UnsupportedOperationException("Transfer unsupported"); }
        @Override public void stageViaHardLink(String path) { throw new SecurityException("Host paths cannot be staged"); }
        @Override public synchronized void removeSplit(String split) {
            writable();
            if (expectedPackage == null || expectedPackage.isEmpty()) {
                throw new IllegalStateException("Must specify a package to remove a split");
            }
            InstalledSplitSet.checkSplitName(split);
            File marker = file(split + REMOVED_SUFFIX);
            if (marker.exists()) return;
            if (getNames().length >= MAX_FILES) throw new IllegalStateException("Too many staged files");
            try { Files.createFile(marker.toPath()); }
            catch (IOException failure) { throw io(); }
        }
        @Override public void addChildSessionId(int child) { throw new UnsupportedOperationException("Multi-package unsupported"); }
        @Override public void removeChildSessionId(int child) { throw new UnsupportedOperationException("Multi-package unsupported"); }
        @Override public void addFile(int location, String name, long length, byte[] metadata, byte[] signature) {
            throw new UnsupportedOperationException("Data loaders unsupported");
        }
        @Override public void removeFile(int location, String name) {
            throw new UnsupportedOperationException("Data loaders unsupported");
        }
        @Override public void requestUserPreapproval(PackageInstaller.PreapprovalDetails details, IntentSender receiver) {
            checkOwner();
            result(receiver, id, expectedPackage, PackageInstaller.STATUS_FAILURE_BLOCKED,
                    "Preapproval unsupported; commit requires the host installation dialog");
        }
        @Override public synchronized void setChecksums(String name, android.content.pm.Checksum[] supplied, byte[] signature) {
            writable(); file(name);
            if (supplied == null) throw new IllegalArgumentException("Missing checksums");
            if (supplied.length == 0) return;
            if (checksums.containsKey(name)) throw new IllegalStateException("Checksums already supplied");
            if (checksums.size() >= MAX_FILES) throw new IllegalStateException("Too many checksum records");
            if (name.endsWith(".dm") || name.endsWith(".idsig") || removalMarker(name)
                    || InstallSessionMetadata.auxiliary(name)) {
                throw new IllegalArgumentException("Checksums require an APK filename");
            }
            checksums.put(name, new InstallSessionMetadata.Digests(supplied, signature));
        }
        @Override public synchronized ParcelFileDescriptor openWriteAppMetadata() {
            writable();
            File file = file(InstallSessionMetadata.APP_METADATA);
            if (writes.containsKey(file.getName())) throw new IllegalStateException("App metadata write active");
            long previous = file.length();
            try { Files.deleteIfExists(file.toPath()); bytes -= previous; }
            catch (IOException e) { throw io(); }
            return openWriter(file, 0, -1, InstallSessionMetadata.MAX_METADATA);
        }
        @Override public synchronized ParcelFileDescriptor getAppMetadataFd() {
            checkOwner();
            if (committing) throw new IllegalStateException("Session committing");
            File file = file(InstallSessionMetadata.APP_METADATA);
            if (writes.containsKey(file.getName())) throw new IllegalStateException("App metadata write active");
            if (!file.isFile()) return null;
            try { return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY); }
            catch (IOException e) { throw io(); }
        }
        @Override public synchronized void removeAppMetadata() {
            writable();
            File file = file(InstallSessionMetadata.APP_METADATA);
            if (writes.containsKey(file.getName())) throw new IllegalStateException("App metadata write active");
            long previous = file.length();
            try { Files.deleteIfExists(file.toPath()); bytes -= previous; }
            catch (IOException e) { throw io(); }
        }
        @Override public synchronized List<String> fetchPackageNames() {
            checkOwner();
            Set<String> packages = new LinkedHashSet<>();
            File[] files = stage.listFiles();
            if (files != null) for (File file : files) {
                String name = file.getName();
                if (!file.isFile() || Files.isSymbolicLink(file.toPath()) || writes.containsKey(name)
                        || removalMarker(name) || name.endsWith(".dm") || name.endsWith(".idsig")
                        || InstallSessionMetadata.auxiliary(name)) continue;
                // A split manifest can establish a staged package name without a base.
                ParseResult<ApkLite> parsed = ApkLiteParseUtils.parseApkLite(
                        ParseTypeImpl.forParsingWithoutPlatformCompat(), file, 0);
                if (!parsed.isError()) packages.add(parsed.getResult().getPackageName());
            }
            return new ArrayList<>(packages);
        }
    }
}
