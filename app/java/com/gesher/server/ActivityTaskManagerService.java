/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.app.ActivityManager;
import android.app.ActivityTaskManager;
import android.app.IActivityClientController;
import android.app.IActivityTaskManager;
import android.app.IAppTask;
import android.app.IApplicationThread;
import android.app.ITaskStackListener;
import android.app.ProfilerInfo;
import android.app.ResultInfo;
import android.app.TaskMoveRequestHandler;
import android.app.TaskWindowingLayerRequestHandler;
import android.app.WaitResult;
import android.app.servertransaction.ActivityConfigurationChangeItem;
import android.app.servertransaction.ActivityRelaunchItem;
import android.app.servertransaction.ActivityResultItem;
import android.app.servertransaction.ClientTransaction;
import android.app.servertransaction.ConfigurationChangeItem;
import android.app.servertransaction.DestroyActivityItem;
import android.app.servertransaction.GesherActivityWindowModeItem;
import android.app.servertransaction.LaunchActivityItem;
import android.app.servertransaction.NewIntentItem;
import android.app.servertransaction.PauseActivityItem;
import android.app.servertransaction.ResumeActivityItem;
import android.app.servertransaction.StartActivityItem;
import android.app.servertransaction.StopActivityItem;
import android.app.servertransaction.TopResumedActivityChangeItem;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IIntentSender;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.ParceledListSlice;
import android.content.pm.ResolveInfo;
import android.content.res.Configuration;
import android.graphics.Rect;
import android.net.Uri;
import android.os.Binder;
import android.os.Handler;
import android.os.Looper;
import android.os.Bundle;
import android.os.IBinder;
import android.os.IRemoteCallback;
import android.os.Parcel;
import android.os.PersistableBundle;
import android.os.RemoteCallbackList;
import android.os.RemoteException;
import android.os.SystemClock;
import android.os.UserHandle;
import android.util.MergedConfiguration;
import android.view.Display;
import android.view.Surface;
import android.window.ActivityWindowInfo;
import android.window.IWindowContainerToken;
import android.window.WindowContainerToken;

import com.android.internal.content.ReferrerIntent;
import com.gesher.app.DeviceProfile;
import com.gesher.app.window.TaskConfiguration;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicLongFieldUpdater;
import java.util.function.Consumer;

/**
 * {@code activity_task}: ActivityTaskManagerService, lite. It keeps what ATMS keeps for
 * an app's activities: the app processes ({@link ProcessRecord}: an
 * {@link IApplicationThread} and its package), the activities ({@link ActivityRecord}: a
 * token, an ActivityInfo, a task, a state, who to send a result to), and drives each
 * Activity with the framework's client transactions, as ATMS does:
 * {@code LaunchActivityItem} and {@code ResumeActivityItem} to start one, then
 * {@code PauseActivityItem}, {@code StopActivityItem} and {@code DestroyActivityItem} to
 * finish it, each step after the app reported the previous one through
 * {@link ActivityClientController}.
 *
 * <p>Activities starting activities (ActivityStarter, lite): the intent is resolved
 * (explicit, or implicit through the manifest's intent filters with CATEGORY_DEFAULT); the
 * new activity goes into the task of the activity that started it (a new task with
 * FLAG_ACTIVITY_NEW_TASK or from outside an activity); the activity in front is paused
 * first and the new one launched once it reports {@code activityPaused}; the paused one
 * is stopped once an activity is idle. A singleTop activity (or FLAG_ACTIVITY_SINGLE_TOP)
 * at the top of the task gets a {@code NewIntentItem} instead of a new instance. When an
 * activity finishes, the activity under it in the task is resumed (with the results sent
 * to it, {@code ActivityResultItem}), then the finished one is stopped and destroyed.
 *
 * <p>Processes: an activity start, a service, a broadcast or a provider for a package with
 * no process starts one ({@link #startProcess}, ProcessList.startProcessLocked): a new
 * dalvikvm running {@code android.app.GesherAppProcess} for the package ({@link Zygote}: no
 * fork on Windows), which attaches with the start sequence number it was given
 * ({@code ActivityThread.attach} ג†’ {@link ActivityManagerService#attachApplication}) and is
 * bound to the package ({@code IApplicationThread.bindApplication}). A process may also
 * start by itself and offer itself (gesher-app {@code --system-server}): a start asked by
 * such a process goes to it. The activities start once the process reports
 * {@code finishAttachApplication}, as with ActivityManagerService. A process with no
 * activity, service or provider client left is told to exit ({@code scheduleExit},
 * {@link #maybeExit}), as ActivityManager kills the process of a removed task or an empty
 * cached process.
 *
 * <p>Lock order: the package manager's monitor ({@code mPm}) before this service's monitor,
 * and this monitor before the URI grant table ({@link UriGrants}). Code holding this monitor
 * never takes {@code mPm}: package currency is read without it ({@link #activityCodeCurrent}),
 * and anything that needs {@code mPm} (preparing or publishing URI grants, caller snapshots)
 * runs before entering this monitor and is revoked afterwards if the commit is refused.
 * Such a batch is published under its own owner: a result's stays with that owner, which
 * the receiving record keeps; a start's intent or a document-picker selection moves to the
 * receiving record's token on commit (UriGrants.transferOwner takes only the grant table's
 * monitor, after this one). Between publication and a refused commit the target package
 * can already use the grants: the window spans one acquisition of this monitor, and the
 * revocation follows as soon as it is released. A
 * refusal means the receiver retired or the start was cancelled meanwhile, so the grants
 * were valid for the target when published; hiding them until the commit would need a
 * second, inactive grant state in {@link UriGrants}.
 */
public final class ActivityTaskManagerService extends IActivityTaskManager.Default {
    @Override
    public android.content.pm.ConfigurationInfo getDeviceConfigurationInfo() {
        Configuration config = DeviceProfile.configuration();
        android.content.pm.ConfigurationInfo info = new android.content.pm.ConfigurationInfo();
        info.reqTouchScreen = config.touchscreen;
        info.reqKeyboardType = config.keyboard;
        info.reqNavigation = config.navigation;
        info.reqInputFeatures = 0;
        // ro.opengles.version, the same value getSystemAvailableFeatures gives.
        info.reqGlEsVersion = PackageManagerService.glEsVersion();
        return info;
    }

    /**
     * How long startActivityAndWait waits for the activity to draw its first frame or be
     * idle. Longer than Android's idle timeout (ActivityTaskSupervisor.IDLE_TIMEOUT, 10 s
     * after the activity resumed): it also covers starting the process, and an app's first
     * start on Windows (dexopt, an interpreted APK) can take minutes.
     */
    private static final long WAIT_TIMEOUT_MS = 300_000;

    private static final AtomicLongFieldUpdater<ProcessRecord> LAST_ACTIVE =
            AtomicLongFieldUpdater.newUpdater(ProcessRecord.class, "lastActive");

    /**
     * Opens a URL no activity of the device handles (http and https; mailto, tel, sms, geo) with Windows'
     * handler (WindowsHost.openUrl): the user's default browser or mail app. The tests
     * replace it (gesher.services.BrowserIntentTest), so that no browser opens.
     */
    static volatile java.util.function.Predicate<String> sOpenExternalUrl = WindowsHost::openUrl;

    /** Windows owns the toasts' per-app controls; Android's Settings APK is not installed. */
    static volatile java.util.function.Predicate<String> sOpenNotificationSettings = WindowsHost::openUrl;

    /** A fixed ms-settings: page for an Android Settings screen (SettingsIntents). */
    static volatile java.util.function.Predicate<String> sOpenSettingsPage = WindowsHost::openUrl;

    /** Per-app Settings screens' results, answered as the Control Center's details close. */
    private volatile SettingsResults mSettingsResults;
    private final Object mSettingsResultsLock = new Object();

    SettingsResults settingsResults() {
        SettingsResults results = mSettingsResults;
        if (results != null) return results;
        synchronized (mSettingsResultsLock) {
            if (mSettingsResults == null) {
                mSettingsResults = new SettingsResults((pending, code) -> {
                    // A fast host close must wait for launch admission to finish
                    // and the covered Activity's pause transaction to be scheduled.
                    synchronized (mLaunchLock) {
                        ControlCenter.forgetResult(pending.token);
                        if (pending.continuation != null) pending.continuation.accept(pending.hostClosed);
                        if (pending.requestCode >= 0) {
                            deliverResult((ActivityRecord) pending.source, pending.resultWho,
                                    pending.requestCode, code, null, (ProcessRecord) pending.process);
                        }
                    }
                });
            }
            return mSettingsResults;
        }
    }

    /**
     * While a host Settings dialog is in front of the caller's task, pause its
     * activity through the same lifecycle path as the native document picker.
     */
    private Runnable coverWithSettings(ActivityRecord source, ProcessRecord sourceProcess, Intent intent) {
        ActivityRecord covered;
        ProcessRecord process;
        boolean pauseNow;
        synchronized (this) {
            if (source.app != sourceProcess || source.finishing || !activityEnabled(source)
                    || !mActivities.contains(source) || mHiddenTasks.contains(source.taskId)) return null;
            covered = topOf(source.taskId);
            process = covered == null ? null : covered.app;
            if (process == null || process.exiting || process.dead || process.pidSuperseded) return null;
            pauseNow = covered.state == State.RESUMED || covered.state == State.RESUMING
                    || covered.state == State.LAUNCHING;
            if (!pauseNow && !covered.resumeAfterNativeUi) return null;
            covered.nativeUiCount++;
            covered.resumeAfterNativeUi = true;
            updateIdle();
        }
        Runnable release = () -> finishSettingsCover(covered);
        try {
            if (pauseNow) pause(covered, false,
                    (intent.getFlags() & Intent.FLAG_ACTIVITY_NO_USER_ACTION) == 0);
            updateTopResumed();
            return release;
        } catch (RuntimeException | Error failure) {
            release.run();
            throw failure;
        }
    }

    private void finishSettingsCover(ActivityRecord covered) {
        synchronized (mLaunchLock) {
            boolean resumeCovered = false, restartTask = false;
            AppTaskRecord task = null;
            synchronized (this) {
                if (--covered.nativeUiCount == 0 && covered.resumeAfterNativeUi
                        && covered.state != State.PAUSING) {
                    covered.resumeAfterNativeUi = false;
                    if (!covered.finishing && covered.state != State.DESTROYED
                            && mActivities.contains(covered) && activityEnabled(covered)
                            && topOf(covered.taskId) == covered && !mHiddenTasks.contains(covered.taskId)) {
                        ProcessRecord current = covered.app;
                        resumeCovered = current != null && processByPid(current.pid) == current
                                && !current.exiting && !current.dead && !current.pidSuperseded;
                        // The cover belongs to the retained ActivityRecord. If it is still in
                        // front, removing the cover can also restart it after process death.
                        task = mAppTasks.get(covered.taskId);
                        restartTask = current == null && task != null && !mTaskOrder.isEmpty()
                                && mTaskOrder.get(mTaskOrder.size() - 1) == covered.taskId;
                    }
                }
                updateIdle();
                notifyAll();
            }
            if (restartTask) moveTaskToFront(covered.taskId, task);
            else if (resumeCovered) { realStartActivity(covered); resume(covered); }
            updateTopResumed();
        }
    }

    /** The Activity that launched the confirmation remains covered until the user decides. */
    final class InstallConfirmationVisit {
        private final ActivityRecord source;
        private final ProcessRecord process;
        private final String resultWho;
        private final int requestCode;
        private boolean resultDelivered;
        private Runnable releaseCover;
        private boolean completed;
        /** An install request: the result follows the install, not the confirmation. */
        private boolean deferred;

        InstallConfirmationVisit(IBinder sourceToken, ProcessRecord expectedProcess,
                String resultWho, int requestCode) {
            synchronized (ActivityTaskManagerService.this) {
                ActivityRecord record = sourceToken == null ? null : forToken(sourceToken);
                ProcessRecord app = record == null ? null : record.app;
                boolean attached = app != null && app == expectedProcess
                        && processByPid(app.pid) == app && !app.exiting && !app.dead
                        && mActivities.contains(record) && !record.finishing
                        && record.state != State.DESTROYED;
                this.source = attached ? record : null;
                this.process = attached ? app : null;
            }
            this.resultWho = resultWho;
            this.requestCode = requestCode;
        }

        void detachResult() {
            deliver(android.app.Activity.RESULT_CANCELED, null);
        }

        /** PackageInstallerService.startInstallIntent: only deliverInstallResult answers. */
        void deferResult() {
            deferred = true;
        }

        private void deliver(int resultCode, Intent data) {
            if (resultDelivered || source == null || requestCode < 0) return;
            resultDelivered = true;
            deliverResult(source, resultWho, requestCode, resultCode, data, process);
        }

        /** An install request's result, once its install really ended (or never started). */
        void deliverInstallResult(int resultCode, Intent data) {
            synchronized (mLaunchLock) {
                deliver(resultCode, data);
            }
        }

        void cover(Intent intent) {
            if (source != null) releaseCover = coverWithSettings(source, process, intent);
        }

        void finish(boolean confirmed) {
            synchronized (mLaunchLock) {
                if (completed) return;
                completed = true;
                try {
                    if (!deferred) {
                        deliver(confirmed ? android.app.Activity.RESULT_OK
                                : android.app.Activity.RESULT_CANCELED, null);
                    }
                } finally {
                    if (releaseCover != null) releaseCover.run();
                }
            }
        }
    }

    /** Runs an installer continuation as serialized launch work (InstallRequest.confirm). */
    int underLaunchLock(java.util.function.IntSupplier action) {
        synchronized (mLaunchLock) {
            return action.getAsInt();
        }
    }

    /** An install request's content (ActivityManagerService.openInstallContent). */
    android.content.res.AssetFileDescriptor openInstallContent(android.net.Uri uri, ApkPackage caller,
            boolean asCaller, java.util.function.Consumer<Runnable> cancel) throws java.io.IOException {
        ActivityManagerService am = mAm;
        if (am == null) throw new java.io.FileNotFoundException("No content provider access");
        return am.openInstallContent(uri, caller, asCaller, cancel);
    }

    /** A live, attached process of exactly {@code code} whose identity a read can use, or -1. */
    synchronized int installReadPid(ApkPackage code) {
        for (int i = mProcesses.size() - 1; i >= 0; i--) {
            ProcessRecord app = mProcesses.get(i);
            if (app.packageCode == code && app.ready && !app.exiting && !app.dead && !app.pidSuperseded
                    && authenticatedPackageCodeForPid(app.pid, app.uid) == code) {
                return app.pid;
            }
        }
        return -1;
    }

    /** Opens the unknown-source choice for an already committed installer continuation. */
    boolean openInstallSourceSettings(String packageName, Intent launchIntent,
            InstallConfirmationVisit visit, java.util.function.Consumer<Boolean> complete) {
        // Host completion cannot pass admission and pause under mLaunchLock.
        SettingsResults results = settingsResults();
        SettingsResults.Pending pending = new SettingsResults.Pending(null, null,
                null, -1, SettingsResults.UNKNOWN_SOURCES, packageName);
        pending.continuation = complete;
        String token = results.register(pending);
        if (token == null) return false;
        if (!ControlCenter.open(packageName, token, results::cancel)) {
            results.discard(token);
            return false;
        }
        visit.cover(launchIntent);
        return true;
    }

    /** A dialog is now visible in this exact Control Center host process. */
    public int settingsScreensShown(int pid, long startedAt, String[] tokens) {
        SettingsResults results = mSettingsResults;
        return results == null ? 0 : results.shown(new SettingsResults.Panel(pid, startedAt), tokens);
    }

    /** The Control Center closed the app details it showed for these requests. */
    public int settingsScreensClosed(String[] tokens) {
        SettingsResults results = mSettingsResults;
        return results == null ? 0 : results.closed(null, tokens);
    }

    public int settingsScreensClosed(int pid, long startedAt, String[] tokens) {
        SettingsResults results = mSettingsResults;
        return results == null ? 0 : results.closed(new SettingsResults.Panel(pid, startedAt), tokens);
    }

    /** The user turned a special access switch in the Control Center (SpecialAccess). */
    public void specialAccessToggled(String packageName, String opName, boolean allowed,
            int panelPid, long panelStartedAt, String[] tokens) {
        SettingsResults results = mSettingsResults;
        if (results != null && tokens.length > 0) {
            results.toggled(new SettingsResults.Panel(panelPid, panelStartedAt), tokens,
                    packageName, opName, allowed);
        }
    }

    /** STARTED: made visible again without being resumed (StartActivityItem). */
    enum State { INITIALIZING, LAUNCHING, RESUMING, RESUMED, PAUSING, PAUSED, STARTED, STOPPING,
            STOPPED, DESTROYING, DESTROYED }

    /** An app process attached to the server. */
    final class ProcessRecord {
        final int pid;
        final int uid;
        final IApplicationThread thread;
        String packageName;  // null until a start binds it to a package
        String processName;  // the manifest component process, within this package UID
        ApkPackage packageCode;
        java.util.function.BooleanSupplier enabledProcessLifetime;
        /** Actual mode captured for this server-spawned process, never an Intent extra. */
        String windowMode;
        boolean windowModeExplicit;
        /** Same immutable app-task presentation as the package's other live processes. */
        boolean separateWindows;
        boolean ready;       // finishAttachApplication came
        /** Told to exit (or dying): no longer handed out. Read without the lock (providers). */
        volatile boolean exiting;
        /** Removed by physical-death cleanup; checked by provider admission after authentication. */
        volatile boolean dead;
        /** A later attachment claimed this PID; it can never belong to this record again. Guarded by ATM. */
        boolean pidSuperseded;
        /** PID replacement is not an intentional stop of a previously running process. */
        volatile boolean recoverAfterPidSupersession;
        /** Ended by the idle reaper: its services bound by others start again (ActiveServices). */
        volatile boolean reaped;
        boolean spawned;     // started by this server (startProcess), not by itself
        /** Actual native generation: a retained child handle or trusted local startup. */
        long nativeStartTime;
        long startSeq;       // distinguishes a late exit from a newer process of this package
        /** When something last used it (uptime): the idle reaper's clock. */
        volatile long lastActive = SystemClock.uptimeMillis();

        /** Used at {@code time}, unless a later use is already noted. */
        void markActive(long time) {
            long observed = lastActive;
            while (time > observed) {
                if (LAST_ACTIVE.compareAndSet(this, observed, time)) return;
                observed = lastActive;
            }
        }
        ProcessExitStatus.Generation exitGeneration;
        /** The configuration it was given last (bindApplication, ConfigurationChangeItem). */
        Configuration config;
        /** Actual manual-driver lifecycle; null for a server-driven application. */
        State inProcessActivityState;
        InProcessActivity inProcessActivity;
        /** Actual activity-start history for BIND_ALLOW_OOM_MANAGEMENT; owned by this process. */
        boolean shortcutHasShownUi;
        final List<ActivityRecord> activities = new ArrayList<>();

        ProcessRecord(int pid, IApplicationThread thread) {
            this.pid = pid;
            this.uid = Binder.getCallingUid();
            this.thread = thread;
        }

        @Override
        public String toString() {
            return "process " + pid + (packageName != null ? " (" + processName + ")" : "");
        }
    }

    /** Server-side origin retained until a result is delivered or forwarded. */
    private static final class PendingActivityResult extends ResultInfo {
        final ActivityRecord source;
        PendingActivityResult(ActivityRecord source, int code, Intent data, IBinder callerToken) {
            super(source.resultWho, source.requestCode, code, data, callerToken);
            this.source = source;
        }
    }

    /** An activity: what ActivityRecord and its Task keep. */
    final class ActivityRecord {
        final IBinder token;
        final IBinder initialCallerInfoAccessToken = new Binder("Initial activity caller");
        final ActivityCallerState callerState = new ActivityCallerState();
        final ActivityInfo info;
        final ApkPackage targetCode;
        java.util.function.BooleanSupplier sourceLifetime;
        int chooserCoverCount;
        boolean resumeAfterChooser;
        final Intent intent;
        final int taskId;
        final int launchedFromPid;
        final String launchedFromPackage;
        /** startActivityForResult: who gets the result, and with which request code. */
        // Result ownership can be transferred by FLAG_ACTIVITY_FORWARD_RESULT.
        // Writes hold the lifecycle monitor; snapshots outside it remain visible.
        volatile ActivityRecord resultTo;
        final String resultWho;
        final int requestCode;
        final long startTime = SystemClock.uptimeMillis();
        // Record construction is guarded by the task-manager monitor. Clock ticks
        // can be shared by several activities and do not establish launch order.
        final long startOrder = mNextActivityOrder++;
        boolean launchFailed;
        ProcessRecord app;
        ProcessExitStatus.Generation launchGeneration;
        /** What TaskInfo calls the task's WindowContainerToken; nothing stands behind it. */
        final WindowContainerToken taskToken =
                new WindowContainerToken(new IWindowContainerToken.Stub() {});
        State state = State.INITIALIZING;
        boolean idle;
        /**
         * The first frame of one of its windows was drawn in its process (ActivityRecord
         * .onWindowsDrawn; ActivityClientController#windowsDrawn). Unlike idle it stays
         * through a resume or relaunch (a preserved window is not drawn "first" again);
         * a new process must draw anew.
         */
        boolean drawn;
        boolean finishing;
        boolean preserveProcessOnFinish;
        int exactAlarmSettings;
        boolean resumeAfterExactAlarmSettings;
        int nativeUiCount;
        boolean resumeAfterNativeUi;
        /** Only an authenticated server chooser may consume its authenticator UI result. */
        Runnable accountCompletion;
        String inheritedWindowMode;
        String activityWindowMode;
        IBinder activityWindowGrant;
        /** The activity in front, being paused before this one launches. */
        ActivityRecord waitingFor;
        /** Paused because another activity came in front: stopped once one is idle. */
        boolean stopWhenIdle;
        /** Results for it (ActivityResultItem), sent when it is resumed. */
        final List<ResultInfo> pendingResults = new ArrayList<>();
        /** Owners of URI grants carried by results accepted for this record. */
        final List<IBinder> resultGrantOwners = new java.util.concurrent.CopyOnWriteArrayList<>();
        /** A replacement launch waits for an outstanding resume's result dispatch. */
        boolean resumeDispatching;
        /** Intents delivered to a history record before its first client launch. */
        final List<ReferrerIntent> pendingNewIntents = new ArrayList<>();
        /** The state it saved when it was last stopped. */
        Bundle savedState;
        PersistableBundle persistentState;
        /**
         * Its theme is translucent or floating (ActivityTheme): it does not occlude the
         * activities below it, as ActivityRecord.occludesParent; convertToTranslucent and
         * convertFromTranslucent change it.
         */
        boolean translucent;
        /** Resumed once the activity in front ({@link #waitingFor}) is paused. */
        boolean resumeAfterPause;
        /** Identity of the launch batch that created this record; never reused for another batch. */
        Object batchOwner;
        /** Published task history; no app instance/process is needed until it is visible. */
        boolean deferredHistory;
        boolean historyEntry;
        boolean launchScheduled;
        /** A launch's queued deliveries belong to an in-flight IPC until it returns. */
        boolean launchDispatching;
        boolean launchingPaused;
        /**
         * The configuration it was launched or relaunched with, or told of last: its
         * package's (locale track: LocaleManagerService.configurationFor) with its task's size
         * override (lifecycle track: TaskConfiguration), see {@link #effectiveConfiguration}.
         */
        Configuration config;
        /** A configuration change waits until it is resumed (it was not in front). */
        boolean configPending;
        /** The size buckets its resources care about (reportSizeConfigurations), or null. */
        android.window.SizeConfigurationBuckets sizeBuckets;
        /**
         * The orientation it asks for (windows3 track): its manifest's screenOrientation,
         * then what setRequestedOrientation sets. The task's rotation follows its top
         * activity's ({@link #updateRotationLocked}).
         */
        int requestedOrientation;
        /** The app was told it is the top resumed activity (TopResumedActivityChangeItem). */
        boolean topSent;

        ActivityRecord(ActivityInfo info, Intent intent, int taskId, int launchedFromPid,
                String launchedFromPackage, ActivityRecord resultTo, String resultWho,
                int requestCode) {
            this(info, intent, taskId, launchedFromPid, launchedFromPackage, resultTo,
                    resultWho, requestCode, mPm.get(info.packageName));
        }

        ActivityRecord(ActivityInfo info, Intent intent, int taskId, int launchedFromPid,
                String launchedFromPackage, ActivityRecord resultTo, String resultWho,
                int requestCode, ApkPackage targetCode) {
            this.info = info;
            this.targetCode = targetCode;
            this.intent = intent;
            this.taskId = taskId;
            this.launchedFromPid = launchedFromPid;
            this.launchedFromPackage = launchedFromPackage;
            this.resultTo = resultTo;
            this.resultWho = resultWho;
            this.requestCode = requestCode;
            this.token = new Binder("ActivityRecord " + info.name);
            this.requestedOrientation = info.screenOrientation;
        }

        String name() {
            return info.packageName + "/" + info.name;
        }

        ComponentName component() {
            return new ComponentName(info.packageName, info.name);
        }

        @Override
        public String toString() {
            return "ActivityRecord{" + name() + " t" + taskId + " " + state + "}";
        }
    }

    private final PackageManagerService mPm;
    private final ActivityClientController mClientImpl = new ActivityClientController(this);
    private final StandIn<IActivityClientController> mClient =
            StandIn.of(IActivityClientController.class, mClientImpl);
    private ActivityManagerService mAm;

    // Guarded by this.
    private final List<ProcessRecord> mProcesses = new ArrayList<>();
    private final List<ActivityRecord> mActivities = new ArrayList<>();
    /** Work for a package's process once it is attached and bound (services, broadcasts). */
    private final List<PendingWork> mPendingWork = new ArrayList<>();
    private final PermissionRequests mPermissionRequests;
    private final ExactAlarmAccessRequests mExactAlarmRequests;
    /** Accepted system Settings requests, including queued/headless windows. Guarded by this. */
    private final java.util.Set<ExactAlarmSettingsSession> mExactAlarmSettingsSessions = new java.util.HashSet<>();
    private BluetoothRequests mBluetoothRequests; // server-local backend injection for tests
    private volatile AuthService mAuth; // confirms ACTION_CONFIRM_DEVICE_CREDENTIAL (ADR 0091)
    private final Set<NativeUiActivity> mNativeUiActivities = new HashSet<>();
    private DialRequests mDialRequests = new DialRequests(); // server-local dialog injection for tests
    private final ThreadLocal<String> mVerifiedCreator = new ThreadLocal<>();
    private final ThreadLocal<ProcessRecord> mVerifiedIntentSenderSource = new ThreadLocal<>();
    private final ThreadLocal<java.util.function.BooleanSupplier> mVerifiedLifetime = new ThreadLocal<>();
    private final ThreadLocal<java.util.function.BooleanSupplier> mVerifiedPublication = new ThreadLocal<>();
    private Runnable mBeforeActivityPublication; // Server-local retirement race fixture.
    private Runnable mBeforeActivityOwnerAuthentication; // Server-local late-finish race fixture.
    private Runnable mBeforeShortcutResolution; // Server-local shortcut publisher race fixture.
    private final ThreadLocal<Runnable> mAccountCompletion = new ThreadLocal<>();
    private final Map<IBinder, Object> mAccountChoosers = new HashMap<>();
    private AccountManagerService mAccounts;
    private AccountChooser.Dialog mAccountDialog; // server-local synthetic fixture injection
    private final Map<Object, DocumentSession> mDocumentPickers = new HashMap<>();
    private DocumentPicker.Backend mDocumentDialog = DocumentPicker.WINDOWS;
    private volatile PrintManagerService mPrint;
    private WindowsShareWork mShareWork = WindowsShareWork.SHARES;
    private WindowsShare.Backend mWindowsShare = WindowsShare.WINDOWS; // server-local UI fixture only
    /** Stream access for Windows Share; null: the sender's providers through mAm. Fixture only. */
    private WindowsShare.Streams mShareStreams;
    /** Where Windows Share copies live while Windows reads them; null: the server's temporary directory. */
    private java.io.File mShareRoot;
    private final Object mShareRootLock = new Object(); // never the ATM monitor: the sweep does disk I/O
    private boolean mShareRootSwept;
    private boolean mShareRootBlocked;
    private final Map<Object, IntentChoice> mIntentChoosers = new HashMap<>();
    private IntentChooser.Dialog mIntentChooserDialog = IntentChooser.HOST; // server-local UI fixture only
    private int mNextTaskId = 1;
    private long mNextActivityOrder = 1;
    /** Tasks moved to the back (their window minimized): none of their activities is visible. */
    private final java.util.Set<Integer> mHiddenTasks = new java.util.HashSet<>();
    /**
     * One window per app (ADR 0088): tasks moved to the back because another task of their
     * package came to the front (also in mHiddenTasks), the package's task in front, and the
     * hidden tasks whose activities are still to be paused and stopped (updateTopResumed).
     */
    private final java.util.Set<Integer> mAppHiddenTasks = new java.util.HashSet<>();
    private final Map<String, Integer> mAppFront = new HashMap<>();
    /** When each app's window last changed the task it shows (uptimeMillis). */
    private final Map<String, Long> mAppFrontSince = new HashMap<>();
    /**
     * How long after a task covers its app's others a window activation cannot bring one of
     * them back: activation events of the covered task's window (the window still shown, a
     * focus change already queued, the launcher bringing the app's window forward) arrive
     * after the task in front was started.
     */
    static final long APP_FRONT_SETTLE_MS = 1000;
    private final List<Integer> mAppHidePending = new ArrayList<>();
    /** Tasks the user resized (resizeTask): their size in pixels; others are the display's. */
    private final android.util.SparseArray<Rect> mTaskBounds = new android.util.SparseArray<>();
    /**
     * Each task's display rotation (Surface.ROTATION_*, absent: ROTATION_0): the display of a
     * device that rotates, turned for the task's top activity's requested orientation
     * (windows3 track, docs/windows3.md). Each task is a window of its own on the desktop, so
     * each has its own.
     */
    private final android.util.SparseIntArray mTaskRotation = new android.util.SparseIntArray();
    /**
     * Tasks by when they came to the front, the latest last (multi-resume, windows3 track):
     * the top resumed activity is the top of the latest that is not at the back.
     */
    private final List<Integer> mTaskOrder = new ArrayList<>();
    /** Stable task identity and base intent, independent of its current activities or process. */
    private final Map<Integer, AppTaskRecord> mAppTasks = new HashMap<>();
    private final RemoteCallbackList<ITaskStackListener> mTaskListeners = new RemoteCallbackList<>();
    private final Executor mTaskCallbacks = Executors.newSingleThreadExecutor(work -> {
        Thread thread = new Thread(work, "task-stack-callbacks");
        thread.setDaemon(true);
        return thread;
    });
    private boolean mTaskCallbackPending; // Guarded by this.
    /** ActivityTaskSupervisor.cleanUpRemovedTask posts cleanUpServices; so does Gesher. */
    private final Executor mRemovedTaskServices = Executors.newSingleThreadExecutor(work -> {
        Thread thread = new Thread(work, "removed-task-services");
        thread.setDaemon(true);
        return thread;
    });
    /** The activity told it is the top resumed one (onTopResumedActivityChanged), or null. */
    private ActivityRecord mTopResumed;

    private volatile Runnable mTopResumedPackageListener;
    private String mLastTopResumedPackage; // Guarded by this.

    /** Current top application's UID for foreground-only service APIs. */
    synchronized int topResumedUid() {
        return mTopResumed != null && mTopResumed.app != null ? mTopResumed.app.uid : -1;
    }

    /** Current top application for scheduler policy, including with legacy shared UIDs. */
    synchronized String topResumedPackage() {
        return mTopResumed != null && mTopResumed.app != null ? mTopResumed.app.packageName : null;
    }

    void setTopResumedPackageListener(Runnable listener) {
        mTopResumedPackageListener = listener;
    }

    /** Processes started for a package and not attached yet, by start sequence number. */
    private final Map<Long, PendingProcess> mStarting = new HashMap<>();
    private long mNextStartSeq = 1;
    private boolean mDeviceStopping;
    private final Map<String, Integer> mProtectedStops = new HashMap<>();
    /** How app processes are started; null: they start by themselves and attach. */
    private volatile ProcessStarter mStarter;
    /** The OS exit code of the latest start, unknown until that process actually exits. */
    private final ProcessExitStatus mExitStatus = new ProcessExitStatus();
    /** Since when (uptimeMillis) no app process runs or starts; 0 while some do. */
    private long mIdleSince = SystemClock.uptimeMillis();
    private boolean mDexoptBusy;

    /** Starts a process for a package and returns its pid (ProcessList's zygote request). */
    interface ProcessStarter {
        int start(String packageName, long startSeq, int targetSdkVersion) throws Exception;

        default int start(String packageName, String processName, long startSeq,
                int targetSdkVersion) throws Exception {
            if (!packageName.equals(processName)) {
                throw new IllegalStateException("Process starter does not support " + processName);
            }
            return start(packageName, startSeq, targetSdkVersion);
        }
        default int start(String packageName, String processName, long startSeq,
                int targetSdkVersion, String windowMode) throws Exception {
            return start(packageName, processName, startSeq, targetSdkVersion);
        }
    }

    private static final class PendingProcess {
        final String packageName;
        final String processName;
        final String reason;
        final String windowMode;
        final boolean windowModeExplicit;
        final boolean separateWindows;
        int pid;
        long nativeStartTime;
        ProcessExitStatus.Generation exitGeneration;
        volatile boolean cancelled;
        ApkPackage owner;
        java.util.function.BooleanSupplier enabledLifetime;

        PendingProcess(String packageName, String processName, String reason) {
            this(packageName, processName, reason, null);
        }
        PendingProcess(String packageName, String processName, String reason, String windowMode) {
            this(packageName, processName, reason, windowMode, false);
        }
        PendingProcess(String packageName, String processName, String reason, String windowMode,
                boolean windowModeExplicit) {
            this(packageName, processName, reason, windowMode, windowModeExplicit,
                    com.gesher.app.window.AppWindows.separate(packageName));
        }
        PendingProcess(String packageName, String processName, String reason, String windowMode,
                boolean windowModeExplicit, boolean separateWindows) {
            this.packageName = packageName;
            this.processName = processName;
            this.reason = reason;
            this.windowMode = windowMode;
            this.windowModeExplicit = windowModeExplicit;
            this.separateWindows = separateWindows;
        }
    }

    private static final class PendingWork {
        final String packageName;
        final String processName;
        final ApkPackage owner;
        final String component;
        final ApkPackage.ComponentKind kind;
        final Consumer<ProcessRecord> work;
        final Runnable canceled;
        ProcessExitStatus.Generation launchGeneration;
        // Attach identity also covers self-attached processes without a start generation.
        ProcessRecord awaitingProcess;

        PendingWork(ApkPackage owner, String component, ApkPackage.ComponentKind kind,
                String processName, Consumer<ProcessRecord> work, Runnable canceled) {
            this.owner = owner;
            this.component = component;
            this.kind = kind;
            this.packageName = owner.packageName;
            this.processName = processName;
            this.work = work;
            this.canceled = canceled;
        }

        boolean current(PackageManagerService pm) {
            return pm.get(packageName) == owner && !pm.isRemovalPending(packageName)
                    && !pm.permissions().isReviewRequired(owner)
                    && (component == null ? owner.matchesEnabledApplication(0)
                            : owner.componentEnabled(component, kind));
        }
    }

    ActivityTaskManagerService(PackageManagerService pm) {
        this(pm, new PermissionRequests(pm));
    }

    ActivityTaskManagerService(PackageManagerService pm, PermissionRequests permissionRequests) {
        mPm = pm;
        mPermissionRequests = permissionRequests;
        mExactAlarmRequests = pm.exactAlarmAccessRequests();
        mBluetoothRequests = new BluetoothRequests(pm);
    }

    PermissionRequests permissionRequests() { return mPermissionRequests; }

    void setActivityManager(ActivityManagerService am) {
        mAm = am;
    }

    /** Captured caller state, never the Binder identity of a later consent worker. */
    boolean componentReviewForeground(int uid, boolean system) {
        if (system) return true;
        AppOpsService.UidState state = appOpsUidStates().get(uid);
        return state != null && state.state() <= android.app.AppOpsManager.UID_STATE_FOREGROUND;
    }

    /**
     * Component requests cannot execute APK code while legacy review is pending.
     * Foreground callers may request the same trusted, asynchronous review as an
     * Activity launch. The caller supplies already authenticated authority and owns
     * cancellation/retry; a background request settles without showing a dialog.
     */
    void requestComponentPermissionReview(ApkPackage owner, boolean foreground,
            java.util.function.BooleanSupplier current, Runnable approved, Runnable canceled) {
        final NativeUiActivity cover;
        boolean eligible = foreground && current.getAsBoolean();
        synchronized (this) {
            cover = eligible && mPm.get(owner.packageName) == owner
                    && !mPm.isRemovalPending(owner.packageName) && owner.matchesEnabledApplication(0)
                    && mNativeUiActivities.size() < 16 ? new NativeUiActivity(null) : null;
        }
        if (cover == null) { canceled.run(); return; }
        long identity = Binder.clearCallingIdentity();
        try {
            cover.pauseCovered(true);
            updateTopResumed();
            mPermissionRequests.reviewPermissions(owner).whenComplete((confirmed, failure) -> {
                long workerIdentity = Binder.clearCallingIdentity();
                try {
                    cover.finish(() -> {
                        boolean cancelAttempted = false;
                        try {
                            if (failure == null && Boolean.TRUE.equals(confirmed) && current.getAsBoolean()
                                    && mPm.get(owner.packageName) == owner
                                    && !mPm.isRemovalPending(owner.packageName)
                                    && owner.matchesEnabledApplication(0)
                                    && !mPm.permissions().isReviewRequired(owner)) approved.run();
                            else { cancelAttempted = true; canceled.run(); }
                        } catch (RuntimeException | LinkageError unavailable) {
                            SystemServer.log("component permission review failed: "
                                    + unavailable.getClass().getSimpleName());
                            if (!cancelAttempted) canceled.run();
                        }
                    });
                } finally { Binder.restoreCallingIdentity(workerIdentity); }
            });
        } catch (RuntimeException | LinkageError unavailable) {
            cover.finish(canceled);
            SystemServer.log("component permission review unavailable: " + unavailable.getClass().getSimpleName());
        } finally { Binder.restoreCallingIdentity(identity); }
    }

    void attachShortcuts(DesktopShortcutService shortcuts) {
        if (mAm != null) mAm.attachShortcuts(shortcuts);
    }

    void attachPrint(PrintManagerService print) {
        mPrint = print;
    }

    /**
     * PrintManager starts its job's dialog IntentSender from the printing activity. As
     * PrintSpooler's PrintActivity, the dialog covers that activity (paused until the
     * job leaves its dialog); Windows' print dialog is owned by the app's window.
     */
    private int startPrintDialog(String creator, Intent intent, IBinder resultToToken) {
        PrintManagerService print = mPrint;
        if (print == null) return ActivityManager.START_INTENT_NOT_RESOLVED;
        final NativeUiActivity cover;
        synchronized (this) {
            ActivityRecord source = resultToToken == null ? null : forToken(resultToToken);
            if (source != null && (source.finishing || source.state == State.DESTROYED)) source = null;
            cover = new NativeUiActivity(source);
        }
        int ownerPid = cover.coveredProcess == null ? 0 : cover.coveredProcess.pid;
        boolean started;
        try {
            started = print.startDialog(creator, intent, ownerPid, cover::awaitPause,
                    () -> cover.finish(() -> { }));
        } catch (RuntimeException | Error failure) {
            cover.finish(() -> { });
            throw failure;
        }
        if (!started) {
            cover.finish(() -> { });
            return ActivityManager.START_CANCELED;
        }
        cover.pauseCovered((intent.getFlags() & Intent.FLAG_ACTIVITY_NO_USER_ACTION) == 0);
        updateTopResumed();
        return ActivityManager.START_SUCCESS;
    }

    synchronized boolean shortcutForeground(int uid) {
        if (mAm == null) return false;
        return mAm.shortcutState(uid, shortcutRoots(), mProcesses, this::shortcutCodeCurrent);
    }

    /** Record real visits even when the process returns to background between API calls. */
    synchronized void noteShortcutForeground(ProcessRecord visited, int state) {
        if (mAm == null) return;
        java.util.Map<ProcessRecord, Integer> roots = shortcutRoots();
        if (visited != null && shortcutProcessCurrent(visited)) {
            roots = new java.util.HashMap<>(roots);
            roots.merge(visited, state, Math::min);
        }
        mAm.shortcutState(-1, roots, mProcesses, this::shortcutCodeCurrent);
    }

    private boolean shortcutProcessCurrent(ProcessRecord app) {
        return app != null && mProcesses.contains(app) && shortcutCodeCurrent(app);
    }

    private boolean shortcutCodeCurrent(ProcessRecord app) {
        return app.ready && !app.dead && !app.exiting
                && !app.pidSuperseded && app.packageCode != null && app.packageCode.uid() == app.uid
                && mPm.get(app.packageName) == app.packageCode && !mPm.isRemovalPending(app.packageName);
    }

    private java.util.Map<ProcessRecord, Integer> shortcutRoots() {
        java.util.Map<ProcessRecord, Integer> roots = null;
        for (ProcessRecord app : mProcesses) {
            if (!app.ready || app.dead || app.exiting || app.pidSuperseded || app.packageCode == null
                    || app.packageCode.uid() != app.uid || mPm.get(app.packageName) != app.packageCode
                    || mPm.isRemovalPending(app.packageName)) continue;
            // OomAdjuster: a process with a visible activity, or one pausing or paused
            // (an activity Gesher keeps paused under a translucent one), is TOP.
            State own = app.inProcessActivityState;
            boolean top = own == State.RESUMED || own == State.RESUMING
                    || own == State.PAUSING || own == State.PAUSED;
            for (ActivityRecord activity : app.activities) {
                if (top) break;
                if (activity.finishing || !mActivities.contains(activity)
                        || !activityCodeCurrent(activity)) continue;
                State state = activity.state;
                boolean visibleState = state == State.RESUMED || state == State.RESUMING
                        || state == State.STARTED
                        || state == State.LAUNCHING && !activity.launchingPaused;
                top = state == State.PAUSING || state == State.PAUSED
                        || visibleState && isVisible(activity);
            }
            if (top) {
                if (roots == null) roots = new java.util.HashMap<>();
                roots.put(app, ActivityManager.PROCESS_STATE_TOP);
            }
        }
        return roots == null ? java.util.Map.of() : roots;
    }

    /** Snapshot actual process/activity state without nesting a service-controller monitor. */
    synchronized java.util.Map<Integer, AppOpsService.UidState> appOpsUidStates() {
        java.util.Map<Integer, AppOpsService.UidState> result = new java.util.HashMap<>();
        for (ProcessRecord app : mProcesses) {
            if (app.dead || app.exiting || app.pidSuperseded || !app.ready
                    || app.packageCode == null || mPm.get(app.packageName) != app.packageCode
                    || mPm.isRemovalPending(app.packageName)) continue;
            int state = android.app.AppOpsManager.UID_STATE_CACHED;
            int capabilities = 0;
            if (app.inProcessActivityState == State.LAUNCHING
                    || app.inProcessActivityState == State.RESUMING
                    || app.inProcessActivityState == State.RESUMED) {
                state = android.app.AppOpsManager.UID_STATE_TOP;
                capabilities = android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_LOCATION
                        | android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_CAMERA
                        | android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_MICROPHONE
                        | android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_AUDIO_CONTROL;
            } else if (app.inProcessActivityState == State.STARTED
                    || app.inProcessActivityState == State.PAUSED) {
                state = android.app.AppOpsManager.UID_STATE_FOREGROUND;
            }
            for (ActivityRecord activity : app.activities) {
                if (activity.finishing || mHiddenTasks.contains(activity.taskId)) continue;
                // LaunchActivityItem runs onCreate/onStart before the accompanying
                // ResumeActivityItem acknowledges the visible launch.
                boolean visibleLaunch = activity.state == State.LAUNCHING && !activity.launchingPaused
                        && mActivities.contains(activity) && activityCodeCurrent(activity)
                        && isVisible(activity);
                if (visibleLaunch || activity.state == State.RESUMED || activity.state == State.RESUMING) {
                    state = android.app.AppOpsManager.UID_STATE_TOP;
                    capabilities = android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_LOCATION
                            | android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_CAMERA
                            | android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_MICROPHONE
                            | android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_AUDIO_CONTROL;
                    break;
                }
                if (activity.state == State.STARTED || activity.state == State.PAUSING
                        || activity.state == State.PAUSED) state = android.app.AppOpsManager.UID_STATE_FOREGROUND;
            }
            AppOpsService.UidState previous = result.get(app.packageCode.uid());
            if (previous != null) {
                state = Math.min(state, previous.state()); capabilities |= previous.capabilities();
            }
            result.put(app.packageCode.uid(), new AppOpsService.UidState(state, capabilities));
        }
        return result;
    }

    UriGrants uriGrants() {
        return mAm != null ? mAm.uriGrants() : null;
    }

    ClipboardImageProvider clipboardImages() {
        ActivityManagerService am = mAm;
        return am != null ? am.providers().clipboardImages() : null;
    }

    /** Resolves a native foreground observation to a current, authenticated application. */
    synchronized boolean ownsForegroundProcess(int uid, long[] foreground) {
        if (foreground == null || foreground.length != 2 || foreground[0] <= 0
                || foreground[0] > Integer.MAX_VALUE || foreground[1] <= 0) return false;
        ProcessRecord app = attachedProcessByPid((int) foreground[0]);
        return app != null && app.ready && !app.dead && !app.exiting && !app.pidSuperseded
                && app.uid == uid && app.nativeStartTime == foreground[1]
                && app.packageCode != null && app.packageCode.uid() == uid
                && mPm.get(app.packageName) == app.packageCode
                && !mPm.isRemovalPending(app.packageName);
    }

    /**
     * Runtime-only admission for the manual ActivityThread driver. No caller package claim
     * or synthetic focus is accepted: the exact admitted APK, native UID/PID and live
     * Windows process generation must agree before any APK classes are loaded.
     */
    synchronized ProcessRecord attachInProcessApplication(ApkPackage owner,
            IApplicationThread thread) {
        int pid = android.os.Process.myPid();
        int uid = android.os.Process.myUid();
        if (mStarter != null || owner == null || owner != mPm.get(owner.packageName)
                || owner.uidPending() || owner.uid() != uid
                || mPm.isRemovalPending(owner.packageName)
                || Binder.getCallingPid() != pid || Binder.getCallingUid() != uid
                || thread == null || attachedProcessByPid(pid) != null) {
            throw new SecurityException("Standalone process does not match its admitted APK");
        }
        long startTime = Zygote.startTime(pid);
        if (startTime <= 0) {
            throw new IllegalStateException("Standalone native process identity is unavailable");
        }
        ProcessRecord app = new ProcessRecord(pid, thread);
        app.packageCode = owner;
        app.nativeStartTime = startTime;
        app.inProcessActivityState = State.STOPPED;
        assignPackage(app, owner.packageName, componentProcess(owner.packageName, null));
        app.ready = true;
        registerAttachedProcess(app);
        updateIdle();
        return app;
    }

    private record InProcessActivity(Binder token, Handler handler,
            java.util.function.BooleanSupplier active, InProcessApplication.ActivityResult result) {}

    private boolean isCurrentInProcessApplication(ProcessRecord app) {
        return app != null && app.inProcessActivityState != null && app.ready
                && !app.dead && !app.exiting && !app.pidSuperseded
                && attachedProcessByPid(app.pid) == app
                && app.packageCode != null && mPm.get(app.packageName) == app.packageCode
                && !mPm.isRemovalPending(app.packageName)
                && app.packageCode.matchesEnabledApplication(0)
                && (app.enabledProcessLifetime == null || app.enabledProcessLifetime.getAsBoolean());
    }

    synchronized Binder registerInProcessActivity(ProcessRecord app,
            java.util.function.BooleanSupplier active, InProcessApplication.ActivityResult result) {
        if (!isCurrentInProcessApplication(app) || app.inProcessActivity != null
                || app.pid != Binder.getCallingPid() || app.uid != Binder.getCallingUid()) {
            throw new SecurityException("Standalone activity requires its admitted process");
        }
        Binder token = new Binder("Standalone activity");
        app.inProcessActivity = new InProcessActivity(token, new Handler(Looper.getMainLooper()),
                Objects.requireNonNull(active), Objects.requireNonNull(result));
        return token;
    }

    /** Manual-driver lifecycle is used for AppOps state, never as proof of Windows focus. */
    synchronized void inProcessActivityState(ProcessRecord app, State state) {
        if (app.inProcessActivityState == null || app.dead || app.exiting
                || !mProcesses.contains(app) || app.packageCode != mPm.get(app.packageName)
                || mPm.isRemovalPending(app.packageName)) return;
        app.inProcessActivityState = state;
        if (app.ready && !app.pidSuperseded && (state == State.RESUMED || state == State.RESUMING)) {
            app.shortcutHasShownUi = true;
        }
        updateIdle();
    }

    void retireInProcessApplication(ProcessRecord app) {
        synchronized (this) {
            if (app.inProcessActivityState == null) {
                throw new IllegalArgumentException("Not a standalone process admission");
            }
            app.ready = false;
            app.exiting = true;
            app.inProcessActivityState = State.STOPPED;
            app.inProcessActivity = null;
        }
        processDied(app);
    }

    void setAccountManager(AccountManagerService accounts) { mAccounts = accounts; }

    private DesktopUsageStatsService mUsageStats;

    void setUsageStats(DesktopUsageStatsService usageStats) { mUsageStats = usageStats; }

    private final java.util.List<java.util.function.BiConsumer<ComponentName, Intent>> mActivityEnded =
            new java.util.concurrent.CopyOnWriteArrayList<>();

    /**
     * Server-local: told the component and launch intent of each activity that ends
     * (destroyed, or its process died). Listeners must not block or take the caller's locks.
     */
    void onActivityEnded(java.util.function.BiConsumer<ComponentName, Intent> listener) {
        mActivityEnded.add(java.util.Objects.requireNonNull(listener));
    }

    private void activityEnded(ActivityRecord record) {
        if (mActivityEnded.isEmpty()) return;
        ComponentName component = new ComponentName(record.info.packageName, record.info.name);
        for (java.util.function.BiConsumer<ComponentName, Intent> listener : mActivityEnded) {
            try {
                listener.accept(component, record.intent);
            } catch (RuntimeException failure) {
                SystemServer.log("activity end listener failed: " + failure);
            }
        }
    }

    void flushUsageStats() {
        if (mUsageStats != null) mUsageStats.flush();
    }

    private void recordUsage(ActivityRecord record, ActivityUsageHistory.State state) {
        if (state == ActivityUsageHistory.State.RESUMED && record.app != null
                && record.app.ready && !record.app.dead && !record.app.exiting && !record.app.pidSuperseded
                && mProcesses.contains(record.app) && mActivities.contains(record)
                && record.app.activities.contains(record) && activityCodeCurrent(record)
                && record.app.uid == record.targetCode.uid()) {
            record.app.shortcutHasShownUi = true;
            noteShortcutForeground(record.app, ActivityManager.PROCESS_STATE_TOP);
        }
        if (mUsageStats != null) {
            ActivityRecord root = rootOf(record.taskId);
            mUsageStats.transition(record.token, record.info.packageName, record.info.name,
                    root == null ? record.info.packageName : root.info.packageName, state);
        }
    }

    private int chooseAccount(IApplicationThread caller, String callingPackage, Intent intent,
            IBinder token, String resultWho, int requestCode) {
        mAm.callers().requirePackage(callingPackage);
        final ActivityRecord source;
        final ProcessRecord process;
        final ApkPackage code;
        final ActivityRecord recipient;
        final ProcessRecord recipientProcess;
        final ApkPackage recipientCode;
        final String targetWho;
        final int targetCode;
        final IBinder reservationKey;
        final boolean forwarded = (intent.getFlags() & Intent.FLAG_ACTIVITY_FORWARD_RESULT) != 0;
        final Object reservation = new Object();
        synchronized (this) {
            source = forToken(token);
            if (source == null || source.app == null || source.app.thread == null
                    || source.finishing || source.state == State.DESTROYED || source.app.exiting
                    || !mProcesses.contains(source.app) || caller == null
                    || source.app.pid != Binder.getCallingPid()
                    || !caller.asBinder().equals(source.app.thread.asBinder())
                    || !source.info.packageName.equals(callingPackage)
                    || !source.info.packageName.equals(source.app.packageName)) {
                throw new SecurityException("Account chooser must come from its own live activity");
            }
            if (forwarded && requestCode >= 0) {
                return ActivityManager.START_FORWARD_AND_REQUEST_CONFLICT;
            }
            if (!forwarded && requestCode < 0) {
                throw new SecurityException("Account chooser must come from its own live activity");
            }
            process = source.app; code = mPm.get(callingPackage);
            if (code == null) throw new SecurityException("Unknown chooser package");
            // Every check that can refuse the start comes before a forwarded result's
            // route is taken from the trampoline: a refused start leaves it in place.
            if (mAccounts == null) return ActivityManager.START_INTENT_NOT_RESOLVED;
            reservationKey = token;
            if (mAccountChoosers.containsKey(reservationKey) || mAccountChoosers.size() >= 16) {
                throw new IllegalStateException("Account chooser already pending");
            }
            if (forwarded) {
                ActivityResultRoute route = takeForwardResultLocked(source);
                recipient = route.recipient;
                targetWho = route.who;
                targetCode = route.requestCode;
                recipientProcess = recipient != null ? recipient.app : null;
                recipientCode = recipient != null ? mPm.get(recipient.info.packageName) : null;
            } else {
                recipient = source;
                recipientProcess = process;
                recipientCode = code;
                targetWho = resultWho;
                targetCode = requestCode;
            }
            mAccountChoosers.put(reservationKey, reservation);
            updateIdle();
        }
        AccountChooser.Lifetime lifetime = new AccountChooser.Lifetime() {
            private boolean valid() {
                if (mAccountChoosers.get(reservationKey) != reservation) return false;
                if (forwarded && recipient == null) {
                    // No activity waits for the result (AOSP shows the chooser all the
                    // same): the choice still grants the starting package the account.
                    return !process.exiting && mProcesses.contains(process)
                            && mPm.get(callingPackage) == code;
                }
                if (forwarded) {
                    return recipient.app == recipientProcess
                            && recipientProcess != null && !recipientProcess.exiting
                            && mProcesses.contains(recipientProcess)
                            && !recipient.finishing && recipient.state != State.DESTROYED
                            && mActivities.contains(recipient)
                            && mPm.get(recipient.info.packageName) == recipientCode;
                }
                return source.app == process
                        && !process.exiting && mProcesses.contains(process)
                        && !source.finishing && source.state != State.DESTROYED
                        && mActivities.contains(source) && mPm.get(callingPackage) == code;
            }
            @Override public boolean active() { synchronized (ActivityTaskManagerService.this) { return valid(); } }
            @Override public boolean whileActive(Runnable action) {
                synchronized (ActivityTaskManagerService.this) {
                    if (!valid()) return false;
                    action.run(); return true;
                }
            }
        };
        try {
            AccountManagerService.ChooserSession session = mAccounts.prepareChooser(callingPackage,
                    process.uid, process.pid, new Intent(intent));
            AccountChooser.Result result = data -> {
                boolean deliver;
                synchronized (ActivityTaskManagerService.this) {
                    deliver = lifetime.active();
                    mAccountChoosers.remove(reservationKey, reservation);
                    updateIdle();
                    ActivityTaskManagerService.this.notifyAll();
                }
                if (deliver && recipient != null && targetCode >= 0) {
                    deliverResult(recipient, targetWho, targetCode, data == null
                            ? android.app.Activity.RESULT_CANCELED : android.app.Activity.RESULT_OK, data);
                }
            };
            final IBinder launchToken = forwarded && recipient != null ? recipient.token : token;
            AccountChooser.Launcher launcher = (authIntent, finished) -> {
                if (authIntent.getComponent() == null || !lifetime.active()) return false;
                // The authenticator's response validator supplies this explicit component;
                // caller extras cannot access this server-private launch capability.
                String previous = mVerifiedCreator.get();
                Runnable oldCompletion = mAccountCompletion.get();
                mVerifiedCreator.set(authIntent.getComponent().getPackageName());
                mAccountCompletion.set(finished);
                long identity = Binder.clearCallingIdentity();
                try {
                    return start(null, new Intent(authIntent), authIntent.getType(), callingPackage,
                            launchToken, null, -1, new ActivityRecord[1]) == ActivityManager.START_SUCCESS;
                } finally {
                    Binder.restoreCallingIdentity(identity);
                    if (previous == null) mVerifiedCreator.remove(); else mVerifiedCreator.set(previous);
                    if (oldCompletion == null) mAccountCompletion.remove(); else mAccountCompletion.set(oldCompletion);
                }
            };
            AccountChooser chooser = mAccountDialog == null
                    ? new AccountChooser(session, lifetime, launcher, result)
                    : new AccountChooser(session, lifetime, launcher, result, mAccountDialog);
            chooser.start();
            return ActivityManager.START_SUCCESS;
        } catch (RuntimeException | Error e) {
            synchronized (this) {
                mAccountChoosers.remove(reservationKey, reservation);
                updateIdle();
                notifyAll();
            }
            // The forwarded route was taken from the trampoline: its recipient learns
            // that no account was chosen (ActivityStarter's RESULT_CANCELED).
            if (forwarded && recipient != null && targetCode >= 0) {
                cancelActivityResult(new ActivityResultRoute(recipient, targetWho, targetCode));
            }
            throw e;
        }
    }

    /** Transient system UI; launch and URI-grant authority stay with the original caller. */
    private final class IntentChoice {
        final Object key;
        final IntentChooser request;
        final String creator;
        final ApkPackage creatorCode;
        final ProcessRecord owner;
        final ActivityRecord origin, covered;
        final ProcessRecord originProcess, coveredProcess;
        final java.util.function.BooleanSupplier delegated, publication;
        final String resultWho;
        final int requestCode, taskId;
        final AppTaskRecord requiredTask;
        final boolean shareIdentity, newTask;
        boolean completed, cancelDelivered;

        IntentChoice(Object key, IntentChooser request, String creator, ApkPackage creatorCode,
                ProcessRecord owner, ActivityRecord origin, ActivityRecord covered,
                java.util.function.BooleanSupplier delegated,
                java.util.function.BooleanSupplier publication, String resultWho, int requestCode,
                int taskId, boolean shareIdentity, boolean newTask, AppTaskRecord requiredTask) {
            this.key = key; this.request = request; this.creator = creator; this.creatorCode = creatorCode;
            this.owner = owner; this.origin = origin; this.covered = covered;
            originProcess = origin == null ? null : origin.app;
            coveredProcess = covered == null ? null : covered.app;
            this.delegated = delegated; this.publication = publication; this.resultWho = resultWho;
            this.requestCode = requestCode; this.taskId = taskId; this.shareIdentity = shareIdentity;
            this.newTask = newTask;
            this.requiredTask = requiredTask;
        }
        boolean creatorCurrent() {
            return (creatorCode == null ? "android".equals(creator)
                    : mPm.get(creator) == creatorCode && !mPm.isRemovalPending(creator))
                    && (delegated == null || delegated.getAsBoolean());
        }
        boolean ownerCurrent() {
            synchronized (ActivityTaskManagerService.this) {
                return !completed && mIntentChoosers.get(key) == this && creatorCurrent()
                        && (requiredTask == null || hasAppTaskLocked(requiredTask))
                        && (publication == null || publication.getAsBoolean())
                        && (owner == null || !owner.exiting && !owner.dead && !owner.pidSuperseded
                            && mProcesses.contains(owner))
                        && (origin == null || origin.app == originProcess && originProcess != null
                            && !originProcess.exiting && !originProcess.dead && !originProcess.pidSuperseded
                            && mProcesses.contains(originProcess) && !origin.finishing
                            && mActivities.contains(origin) && activityEnabled(origin));
            }
        }
        boolean coveredCurrent() {
            return covered == null || covered.app == coveredProcess && coveredProcess != null
                    && !coveredProcess.exiting && !coveredProcess.dead && !coveredProcess.pidSuperseded
                    && mProcesses.contains(coveredProcess) && !covered.finishing
                    && mActivities.contains(covered) && activityEnabled(covered)
                    && topOf(covered.taskId) == covered;
        }
        boolean active() {
            synchronized (ActivityTaskManagerService.this) {
                return ownerCurrent() && coveredCurrent()
                        && (covered == null || !mHiddenTasks.contains(covered.taskId));
            }
        }
    }

    private int chooseIntent(Intent incoming, String verifiedCaller, ProcessRecord process,
            boolean internalCreator, java.util.function.BooleanSupplier delegated,
            java.util.function.BooleanSupplier publication, IBinder resultTo, String resultWho,
            int requestCode, int launchTaskId, boolean shareIdentity, ActivityRecord[] started,
            AppTaskRecord requiredTask) {
        String creator = verifiedCaller == null ? "android" : verifiedCaller;
        final ApkPackage creatorCode;
        final android.content.pm.ApplicationInfo creatorInfo;
        synchronized (mPm) {
            creatorCode = mPm.get(creator);
            creatorInfo = creatorCode != null ? creatorCode.applicationInfo(0) : mPm.getApplicationInfo(creator, 0, 0);
        }
        if (creatorInfo == null) return ActivityManager.START_CANCELED;
        DocumentPicker.Backend documents = mDocumentDialog;
        WindowsShare.Backend share = mWindowsShare;
        IntentChooser request = new IntentChooser(mPm, verifiedCaller, incoming,
                mAm == null ? null : mAm.mimeResolver(creatorInfo, process),
                documents != null && documents.available(), share != null && share.available());
        // A document target's system picker is one of the options (IntentChooser.Option
        // documentPicker); as the only one it auto-launches like any single choice.
        if (request.unsupported || request.options.isEmpty()) return ActivityManager.START_INTENT_NOT_RESOLVED;
        IntentChooser.Dialog dialog = mIntentChooserDialog;
        // Check the actual JNI backend before accepting a chooser that needs UI.
        if (!request.autoLaunch && (dialog == null || !dialog.available())) {
            return ActivityManager.START_INTENT_NOT_RESOLVED;
        }
        final IntentChoice choice;
        boolean pauseCovered;
        synchronized (this) {
            if (requiredTask != null && !hasAppTaskLocked(requiredTask)) return ActivityManager.START_CANCELED;
            ActivityRecord origin = resultTo == null ? null : forToken(resultTo);
            if (resultTo != null && (origin == null || origin.app == null || origin.finishing
                    || !activityEnabled(origin) || !mProcesses.contains(origin.app)
                    || origin.app.exiting || origin.app.dead
                    || !internalCreator && origin.app != process)) {
                throw new SecurityException("Chooser source must belong to its live caller activity");
            }
            boolean newTask = requiredTask == null && origin == null
                    || (incoming.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                    || origin != null && origin.info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE
                    || requestCode < 0 && (incoming.getFlags() & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0;
            int taskId = launchTaskId >= 0 && topOf(launchTaskId) != null ? launchTaskId
                    : !newTask ? origin.taskId : -1;
            ActivityRecord covered = taskId >= 0 ? topOf(taskId) : focusedTaskTopLocked();
            // Native UI can already cover the focused task without removing it.
            if (taskId < 0 && covered != null && covered.app == null) covered = null;
            Object key = origin != null ? origin.token : process != null ? process.thread.asBinder() : new Object();
            if (mIntentChoosers.size() >= 16 || mIntentChoosers.containsKey(key)) return ActivityManager.START_CANCELED;
            choice = new IntentChoice(key, request, creator, creatorCode,
                    internalCreator ? null : process, origin, covered, delegated, publication,
                    resultWho, requestCode, taskId, shareIdentity, newTask, requiredTask);
            mIntentChoosers.put(key, choice);
            if (!choice.ownerCurrent() || !choice.coveredCurrent()) {
                mIntentChoosers.remove(key); return ActivityManager.START_CANCELED;
            }
            pauseCovered = covered != null && (covered.state == State.RESUMED
                    || covered.state == State.RESUMING || covered.state == State.LAUNCHING);
            if (covered != null) {
                covered.chooserCoverCount++;
                covered.resumeAfterChooser = true;
                if (taskId >= 0) { mHiddenTasks.remove(taskId); focusTaskLocked(taskId); }
            }
            // A chooser can be the only visible UI (NEW_TASK without an ActivityRecord).
            // Its real reservation owns device use through the native worker's cleanup.
            updateIdle();
        }
        try {
            if (choice.newTask && choice.origin != null && requestCode >= 0) {
                choice.cancelDelivered = true;
                deliverResult(choice.origin, resultWho, requestCode, android.app.Activity.RESULT_CANCELED, null);
            }
            if (pauseCovered) pause(choice.covered, false,
                    (incoming.getFlags() & Intent.FLAG_ACTIVITY_NO_USER_ACTION) == 0);
            if (request.autoLaunch && request.options.get(0).windowsShare) {
                // Reading the sender's streams must not hold its Binder thread: the share
                // is prepared like a chosen dialog row, on the chooser's own worker.
                updateTopResumed();
                Thread worker = new Thread(() -> {
                    try {
                        if (awaitCoveredPause(choice)) shareIntentChoice(choice, request.options.get(0));
                    } catch (RuntimeException | LinkageError failure) {
                        SystemServer.log("windows share unavailable: " + failure.getClass().getSimpleName());
                    } finally { finishIntentChoice(choice, false); }
                }, "intent-chooser");
                worker.setDaemon(true);
                worker.start();
                return ActivityManager.START_SUCCESS;
            }
            if (request.autoLaunch) {
                int result = launchIntentChoice(choice, 0, started);
                finishIntentChoice(choice, ActivityManager.isStartResultSuccessful(result));
                return result;
            }
            updateTopResumed();
            Thread worker = new Thread(() -> {
                boolean launched = false;
                try {
                    // A modal host dialog must not block the caller's Binder/UI thread.
                    if (!awaitCoveredPause(choice)) return;
                    String[] labels = new String[request.options.size()];
                    boolean[] enabled = new boolean[labels.length];
                    for (int i = 0; i < labels.length; ++i) {
                        labels[i] = request.options.get(i).label;
                        enabled[i] = !request.options.get(i).suspended();
                    }
                    int index = dialog.choose(creator, request.title, labels, enabled, choice::active);
                    if (choice.active() && index >= 0 && index < labels.length) {
                        if (request.options.get(index).windowsShare) {
                            // Not an activity launch: the chooser then ends as Android's does
                            // after a system action, with RESULT_CANCELED to its recipient.
                            shareIntentChoice(choice, request.options.get(index));
                        } else {
                            launched = ActivityManager.isStartResultSuccessful(
                                    launchIntentChoice(choice, index, new ActivityRecord[1]));
                        }
                    }
                } catch (RuntimeException | LinkageError failure) {
                    SystemServer.log("intent chooser unavailable: " + failure.getClass().getSimpleName());
                } finally { finishIntentChoice(choice, launched); }
            }, "intent-chooser");
            worker.setDaemon(true);
            worker.start();
            return ActivityManager.START_SUCCESS;
        } catch (RuntimeException | Error failure) {
            finishIntentChoice(choice, false);
            throw failure;
        }
    }

    /**
     * Waits for the covered activity's onPause before host UI covers it, bounded like
     * Android's pause timeout. False when the choice ended or the worker was interrupted.
     */
    private boolean awaitCoveredPause(IntentChoice choice) {
        synchronized (this) {
            long until = SystemClock.uptimeMillis() + 500;
            while (choice.active() && choice.covered != null && choice.covered.state == State.PAUSING) {
                long left = until - SystemClock.uptimeMillis();
                if (left <= 0) break;
                try {
                    wait(left);
                } catch (InterruptedException interrupted) {
                    Thread.currentThread().interrupt();
                    return false;
                }
            }
        }
        return choice.active();
    }

    private int launchIntentChoice(IntentChoice choice, int index, ActivityRecord[] started) {
        IntentChooser.Option option = choice.request.options.get(index);
        if (option.documentPicker) return launchDocumentChoice(choice, option);
        if (option.windowsShare) return ActivityManager.START_CANCELED; // never an activity
        if (!choice.active() || !option.current(mPm, choice.creator)) return ActivityManager.START_CANCELED;
        Intent launch = IntentChooser.snapshot(option.intent);
        if (choice.newTask) launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        boolean newTask = (launch.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0;
        long identity = Binder.clearCallingIdentity();
        try {
            int result = withVerifiedCreator(choice.creator, choice::creatorCurrent,
                    () -> choice.active() && mPm.get(option.component.getPackageName()) == option.code
                            && !mPm.isRemovalPending(option.component.getPackageName())
                            && option.code.componentEnabled(option.component.getClassName(), ApkPackage.ComponentKind.ACTIVITY),
                    () -> start(null, launch, launch.getType(), choice.creator,
                            choice.origin == null ? null : choice.origin.token, choice.resultWho,
                            newTask ? -1 : choice.requestCode, choice.taskId, choice.shareIdentity,
                            started, choice.requiredTask));
            if (ActivityManager.isStartResultSuccessful(result)) {
                if (newTask && choice.origin != null && choice.requestCode >= 0 && !choice.cancelDelivered) {
                    choice.cancelDelivered = true;
                    deliverResult(choice.origin, choice.resultWho, choice.requestCode, android.app.Activity.RESULT_CANCELED, null);
                }
                if (choice.request.callback != null) {
                    Intent notification = new Intent().putExtra(Intent.EXTRA_CHOSEN_COMPONENT, option.component)
                            .putExtra(Intent.EXTRA_CHOOSER_RESULT, new android.service.chooser.ChooserResult(
                                    android.service.chooser.ChooserResult.CHOOSER_RESULT_SELECTED_COMPONENT,
                                    option.component, false));
                    // The callback is a caller-supplied PendingIntent capability. It runs only
                    // after normal activity admission and URI-grant publication succeeded.
                    try { mAm.sendIntentSender(null, choice.request.callback.getTarget(),
                            choice.request.callback.getWhitelistToken(), android.app.Activity.RESULT_OK,
                            notification, null, null, null, null); }
                    catch (RuntimeException ignored) { SystemServer.log("chosen component callback unavailable"); }
                }
            }
            return result;
        } finally { Binder.restoreCallingIdentity(identity); }
    }

    /**
     * The chooser's system-picker entry: the original document request goes to the
     * host picker with the chooser caller's result route, creator and task. The
     * chooser's NEW_TASK, NO_USER_ACTION and NEW_DOCUMENT flags carry over; a
     * new-task chooser already returned the caller's RESULT_CANCELED, so the picker
     * then has no result recipient, as for a chosen activity. Called without ATM,
     * launch or package locks: the picker initializes its provider transport and
     * takes only this service's monitor for its own reservation.
     */
    private int launchDocumentChoice(IntentChoice choice, IntentChooser.Option option) {
        if (!choice.active()) return ActivityManager.START_CANCELED;
        Intent document = IntentChooser.snapshot(option.intent);
        int forward = choice.request.chooser.getFlags() & (Intent.FLAG_ACTIVITY_NEW_TASK
                | Intent.FLAG_ACTIVITY_NO_USER_ACTION | Intent.FLAG_ACTIVITY_NEW_DOCUMENT);
        if (choice.newTask) forward |= Intent.FLAG_ACTIVITY_NEW_TASK;
        document.addFlags(forward);
        boolean newTask = (document.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0;
        long identity = Binder.clearCallingIdentity();
        try {
            int result = withVerifiedCreator(choice.creator, choice::creatorCurrent, choice::active,
                    () -> startDocumentPicker(null, choice.creator, document, null,
                            choice.origin == null ? null : choice.origin.token, choice.resultWho,
                            newTask ? -1 : choice.requestCode, choice.taskId, choice.requiredTask));
            if (ActivityManager.isStartResultSuccessful(result) && newTask && choice.origin != null
                    && choice.requestCode >= 0 && !choice.cancelDelivered) {
                choice.cancelDelivered = true;
                deliverResult(choice.origin, choice.resultWho, choice.requestCode,
                        android.app.Activity.RESULT_CANCELED, null);
            }
            return result;
        } catch (IllegalArgumentException invalid) {
            // IntentChooser offered only a validated request; a late failure cancels
            // this choice (RESULT_CANCELED through finishIntentChoice), never the start.
            SystemServer.log("intent chooser: document picker request rejected: " + invalid.getMessage());
            return ActivityManager.START_CANCELED;
        } finally { Binder.restoreCallingIdentity(identity); }
    }

    /**
     * The chooser's Windows Share entry (docs/windows-share.md). Its streams are read only
     * when an Android row would have carried them: the prepared target holds
     * FLAG_GRANT_READ_URI_PERMISSION (explicit, or added by the framework's SEND
     * migration) and the creator could grant each URI to a recipient without access of
     * its own. The copies are then made through the providers, and Windows' Share UI
     * opens from the covered application's window. Returns once it shows or failed; the
     * copies are removed when the share is over: Windows completes or releases it, or
     * 30 seconds after it was dismissed or its request failed, or 30 minutes after it
     * opened at the latest. Nothing is reported to a chooser callback: Windows targets
     * are not Android components. A text share's preview image is read the same way
     * ({@link #copySharePreview}) and given to Windows only as the package's thumbnail,
     * which the target may read; when it cannot be read, the text is shared without
     * it. Called on the chooser worker without ATM, launch or package monitors.
     */
    private void shareIntentChoice(IntentChoice choice, IntentChooser.Option option) {
        WindowsShare.Backend backend = mWindowsShare;
        WindowsShare.Payload payload = WindowsShare.payload(option.intent);
        if (backend == null || payload == null || !choice.active()) return;
        try {
            mShareWork.execute(choice::active, (control, shown) -> {
                long identity = Binder.clearCallingIdentity();
                WindowsShareFiles files = null, preview = null;
                try {
                    requireDelegableStreams(choice, option.intent, payload.streams());
                    var creatorInfo = choice.creatorCode != null ? choice.creatorCode.applicationInfo(0)
                            : mPm.getApplicationInfo(choice.creator, 0, 0);
                    if (creatorInfo == null) return;
                    String senderLabel = creatorInfo.nonLocalizedLabel != null
                            ? creatorInfo.nonLocalizedLabel.toString() : choice.creator;
                    String title = WindowsShare.title(payload, choice.request.chooser, senderLabel);
                    files = payload.streams().isEmpty() ? null : copyShareStreams(choice, creatorInfo, payload, control);
                    preview = payload.preview() == null ? null
                            : copySharePreview(choice, option.intent, creatorInfo, payload.preview(), control);
                    control.check();
                    WindowsShare.Session session = backend.show(title, payload.text(), payload.html(),
                            files != null ? files.files : List.of(), preview != null ? preview.files.get(0) : null,
                            shareOwnerPid(choice), control::live);
                    shown.getAsBoolean();
                    session.awaitEnd();
                } finally {
                    if (files != null && !files.delete()) {
                        control.retain();
                        SystemServer.log("windows share: copies remain in " + files.directory);
                    }
                    if (preview != null && !preview.delete()) {
                        control.retain();
                        SystemServer.log("windows share: the preview copy remains in " + preview.directory);
                    }
                    Binder.restoreCallingIdentity(identity);
                }
            });
        } catch (java.io.IOException failure) {
            SystemServer.log("windows share: " + failure.getMessage());
        }
    }

    /**
     * Throws SecurityException unless every stream would reach a chosen Android app:
     * the same grant flag and the same UriGrants check, with the creator's UID.
     */
    private void requireDelegableStreams(IntentChoice choice, Intent prepared, List<android.net.Uri> streams) {
        if (streams.isEmpty()) return;
        if ((prepared.getFlags() & Intent.FLAG_GRANT_READ_URI_PERMISSION) == 0) {
            throw new SecurityException("the share grants no read access to its streams");
        }
        UriGrants grants = uriGrants();
        if (grants == null) throw new SecurityException("URI grants are unavailable");
        int creatorUid = choice.creatorCode != null ? choice.creatorCode.uid() : android.os.Process.SYSTEM_UID;
        for (android.net.Uri uri : streams) {
            grants.checkGrantUriPermission_ignoreNonSystem(creatorUid, null, uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION, 0);
        }
    }

    /** Read-only copies of the streams for Windows targets, named as the provider names them. */
    private WindowsShareFiles copyShareStreams(IntentChoice choice,
            android.content.pm.ApplicationInfo creatorInfo, WindowsShare.Payload payload, WindowsShareWork.Control control)
            throws java.io.IOException {
        WindowsShare.Streams streams = mShareStreams != null ? mShareStreams
                : mAm.shareStreams(creatorInfo, choice.owner, control);
        List<android.net.Uri> uris = payload.streams();
        List<WindowsShareFiles.Source> sources = new ArrayList<>(uris.size());
        for (android.net.Uri uri : uris) {
            control.check();
            String type = streams.type(uri);
            // The share's own type names a single stream's content only when it is exact.
            if (type == null && uris.size() == 1 && payload.type() != null && !payload.type().contains("*")) {
                type = payload.type();
            }
            String extension = type == null ? null
                    : android.webkit.MimeTypeMap.getSingleton().getExtensionFromMimeType(type);
            control.check();
            String name = streams.displayName(uri);
            control.check();
            sources.add(new WindowsShareFiles.Source() {
                @Override public java.io.InputStream open() throws java.io.IOException { return control.watch(streams.open(uri)); }
                @Override public String displayName() { return name; }
                @Override public String extension() { return extension; }
            });
        }
        return WindowsShareFiles.copy(shareRoot(), sources, control::live, WindowsShareFiles.MAX_BYTES, control::retain);
    }

    /**
     * A read-only copy of a text share's preview image (WindowsShare.Payload.preview), or
     * null when the share goes on without one. It is read only as a stream would be: the
     * prepared target grants read access and the creator could delegate it
     * ({@link #requireDelegableStreams}), through the creator's provider access, while the
     * creator's provider still reports an image type, and up to
     * {@link WindowsShare#MAX_PREVIEW_BYTES}. Any other failure leaves the share without a
     * preview and is logged; only the share's own cancellation or deadline ends it.
     */
    private WindowsShareFiles copySharePreview(IntentChoice choice, Intent prepared,
            android.content.pm.ApplicationInfo creatorInfo, android.net.Uri uri, WindowsShareWork.Control control)
            throws java.io.InterruptedIOException {
        try {
            requireDelegableStreams(choice, prepared, List.of(uri));
            WindowsShare.Streams streams = mShareStreams != null ? mShareStreams
                    : mAm.shareStreams(creatorInfo, choice.owner, control);
            control.check();
            String type = streams.type(uri);
            control.check();
            if (!WindowsShare.previewType(type)) throw new java.io.IOException("its type is " + type);
            String extension = android.webkit.MimeTypeMap.getSingleton()
                    .getExtensionFromMimeType(Intent.normalizeMimeType(type));
            WindowsShareFiles.Source source = new WindowsShareFiles.Source() {
                @Override public java.io.InputStream open() throws java.io.IOException { return control.watch(streams.open(uri)); }
                @Override public String displayName() { return "preview"; }
                @Override public String extension() { return extension; }
            };
            return WindowsShareFiles.copy(shareRoot(), List.of(source), control::live,
                    WindowsShare.MAX_PREVIEW_BYTES, control::retain);
        } catch (java.io.InterruptedIOException canceled) {
            throw canceled;
        } catch (java.io.IOException | RuntimeException unreadable) {
            control.check();  // a read the share's cancellation broke ends the share, not only its preview
            SystemServer.log("windows share: sharing without its preview image, which could not be read: "
                    + unreadable.getMessage());
            return null;
        }
    }

    /** The application window the Share UI belongs to: the covered activity's, else the caller's. */
    private static int shareOwnerPid(IntentChoice choice) {
        if (choice.coveredProcess != null) return choice.coveredProcess.pid;
        if (choice.originProcess != null) return choice.originProcess.pid;
        return choice.owner != null ? choice.owner.pid : 0;
    }

    private java.io.File shareRoot() throws java.io.IOException {
        java.io.File root = mShareRoot != null ? mShareRoot
                : new java.io.File(System.getProperty("java.io.tmpdir", "."), "gesher_share");
        synchronized (mShareRootLock) {
            if (!mShareRootSwept || mShareRootBlocked) {
                WindowsShareFiles.sweep(root, System.currentTimeMillis(), WindowsShareFiles.STALE_MS);
                mShareRootBlocked = WindowsShareFiles.hasCopies(root);
                mShareRootSwept = true;
            }
        }
        if (mShareRootBlocked) throw new java.io.IOException("Previous Windows share copies await cleanup");
        return root;
    }

    private void finishIntentChoice(IntentChoice choice, boolean launched) {
        boolean deliver, resumeCovered;
        synchronized (this) {
            if (choice.completed) return;
            deliver = choice.ownerCurrent() && !launched && !choice.cancelDelivered && choice.requestCode >= 0;
            choice.completed = true;
            mIntentChoosers.remove(choice.key, choice);
            ActivityRecord covered = choice.covered;
            resumeCovered = false;
            if (covered != null) {
                covered.chooserCoverCount--;
                if (covered.chooserCoverCount == 0 && covered.state != State.PAUSING) {
                    covered.resumeAfterChooser = false;
                    resumeCovered = covered.app == choice.coveredProcess && !covered.finishing
                            && !choice.coveredProcess.exiting && !choice.coveredProcess.dead
                            && activityEnabled(covered) && topOf(covered.taskId) == covered
                            && !mHiddenTasks.contains(covered.taskId);
                }
            }
            updateIdle();
            notifyAll();
        }
        if (deliver) deliverResult(choice.origin, choice.resultWho, choice.requestCode,
                android.app.Activity.RESULT_CANCELED, null);
        if (resumeCovered) { realStartActivity(choice.covered); resume(choice.covered); }
        updateTopResumed();
    }

    private static void accountActivityFinished(ActivityRecord record) {
        Runnable completion = record.accountCompletion;
        record.accountCompletion = null;
        if (completion != null) completion.run();
    }

    private final class DocumentSession {
        final Object key;
        final ActivityRecord origin, recipient, covered;
        final ProcessRecord process, originProcess, coveredProcess;
        final ApkPackage creator;
        final java.util.function.BooleanSupplier delegated;
        final String resultWho;
        final int requestCode;
        final AppTaskRecord requiredTask;

        DocumentSession(Object key, ActivityRecord origin, ActivityRecord recipient,
                ActivityRecord covered, ProcessRecord process, ApkPackage creator,
                java.util.function.BooleanSupplier delegated, String resultWho, int requestCode,
                AppTaskRecord requiredTask) {
            this.key = key; this.origin = origin; this.recipient = recipient; this.covered = covered;
            this.process = process; this.creator = creator; this.delegated = delegated;
            this.resultWho = resultWho; this.requestCode = requestCode;
            this.requiredTask = requiredTask;
            originProcess = origin == null ? null : origin.app;
            coveredProcess = covered == null ? null : covered.app;
        }

        boolean active() {
            synchronized (ActivityTaskManagerService.this) {
                return mDocumentPickers.get(key) == this
                        && (requiredTask == null || hasAppTaskLocked(requiredTask))
                        && (process == null || liveProcess(process))
                        && (creator == null || mPm.get(creator.packageName) == creator
                            && !mPm.isRemovalPending(creator.packageName) && creator.matchesEnabledApplication(0))
                        && (delegated == null || delegated.getAsBoolean())
                        && (origin == null || origin.app == originProcess && originProcess != null
                            && liveProcess(originProcess)
                            && !origin.finishing && origin.state != State.DESTROYED
                            && mActivities.contains(origin) && activityEnabled(origin));
            }
        }

        private boolean liveProcess(ProcessRecord record) {
            return !record.exiting && !record.dead && !record.pidSuperseded
                    && mProcesses.contains(record)
                    && (record.enabledProcessLifetime == null || record.enabledProcessLifetime.getAsBoolean());
        }

        void awaitPause() {
            if (covered == null) return;
            synchronized (ActivityTaskManagerService.this) {
                long until = SystemClock.uptimeMillis() + 500;
                while (active() && covered.app == coveredProcess && covered.state == State.PAUSING) {
                    long left = until - SystemClock.uptimeMillis();
                    if (left <= 0) break;
                    try { ActivityTaskManagerService.this.wait(left); }
                    catch (InterruptedException interrupted) { Thread.currentThread().interrupt(); return; }
                }
            }
        }
    }

    private int startDocumentPicker(IApplicationThread caller, String creatorName, Intent intent,
            String resolvedType, IBinder originToken, String resultWho, int requestCode, int launchTaskId,
            AppTaskRecord requiredTask) {
        final DocumentPicker.Backend backend = mDocumentDialog;
        if (!DocumentPicker.resolves(intent, resolvedType) || !backend.available()) {
            return ActivityManager.START_INTENT_NOT_RESOLVED;
        }
        final ApkPackage creator = mPm.get(creatorName);
        final DocumentPicker.Request request = new DocumentPicker.Request(intent, resolvedType,
                creator == null ? 36 : creator.parsed.getTargetSdkVersion());
        final DocumentsStorageProvider provider = mAm.documents();
        provider.holder(); // Initialize the real framework transport before exposing any result URI.
        final DocumentSession session;
        final boolean cancelResult;
        boolean pauseCovered = false;
        synchronized (this) {
            if (requiredTask != null && !hasAppTaskLocked(requiredTask)) return ActivityManager.START_CANCELED;
            ProcessRecord process = callerProcess(Binder.getCallingPid());
            ActivityRecord origin = originToken == null ? null : forToken(originToken);
            boolean internal = mVerifiedCreator.get() != null;
            if (originToken != null && (origin == null || origin.app == null
                    || !internal && (process == null || origin.app != process || caller == null
                        || !caller.asBinder().equals(process.thread.asBinder()))
                    || origin.finishing || origin.state == State.DESTROYED || !activityEnabled(origin))) {
                throw new SecurityException("Document result must belong to its live caller activity");
            }
            if (requestCode >= 0 && origin == null) {
                throw new SecurityException("Document result requires a live activity");
            }
            if (!internal && !mAm.callers().isSystem() && (process == null || creator == null
                    || !creator.packageName.equals(process.packageName))) {
                throw new SecurityException("Document picker requires its authenticated process");
            }
            Object key = origin == null ? (process == null ? new Object() : process) : origin.token;
            if (mDocumentPickers.containsKey(key) || mDocumentPickers.size() >= 16) {
                return ActivityManager.START_CANCELED;
            }
            boolean newTask = requiredTask == null && origin == null
                    || (intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                    || origin != null && origin.info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE
                    || requestCode < 0 && (intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0;
            cancelResult = origin != null && requestCode >= 0 && newTask;
            ActivityRecord recipient = origin != null && requestCode >= 0 && !newTask ? origin : null;
            int task = launchTaskId >= 0 && topOf(launchTaskId) != null ? launchTaskId
                    : !newTask ? origin.taskId : -1;
            ActivityRecord covered = task >= 0 ? topOf(task) : focusedTaskTopLocked();
            if (task < 0 && covered != null && covered.app == null) covered = null;
            session = new DocumentSession(key, origin, recipient, covered, process, creator,
                    mVerifiedLifetime.get(), resultWho, requestCode, requiredTask);
            mDocumentPickers.put(key, session);
            if (task >= 0) { mHiddenTasks.remove(task); focusTaskLocked(task); }
            if (covered != null) {
                covered.nativeUiCount++;
                covered.resumeAfterNativeUi = true;
                pauseCovered = covered.state == State.RESUMED || covered.state == State.RESUMING
                        || covered.state == State.LAUNCHING;
            }
            // A picker may be the only live UI in a headless caller. Keep its
            // reservation until the native window and selection worker return.
            updateIdle();
        }
        try {
            if (cancelResult) deliverResult(session.origin, resultWho, requestCode,
                    android.app.Activity.RESULT_CANCELED, null);
            if (pauseCovered) pause(session.covered, false,
                    (intent.getFlags() & Intent.FLAG_ACTIVITY_NO_USER_ACTION) == 0);
            updateTopResumed();
            Thread worker = new Thread(() -> {
                long identity = Binder.clearCallingIdentity();
                DocumentPicker.Result result = null;
                boolean accepted = false;
                try {
                    session.awaitPause();
                    if (!session.active()) return;
                    int ownerPid = session.coveredProcess != null ? session.coveredProcess.pid
                            : session.originProcess != null ? session.originProcess.pid
                            : session.process != null ? session.process.pid : 0;
                    if (request.rejection != null) {
                        // Accepted like Android's picker activity, which then cancels.
                        SystemServer.log("document-picker: request cancelled: " + request.rejection);
                    }
                    String[] selected = request.rejection != null ? null
                            : backend.pick(request, ownerPid, session::active);
                    if (!session.active()) return;
                    result = DocumentPicker.select(request, selected, provider, backend);
                    ActivityRecord recipient;
                    synchronized (ActivityTaskManagerService.this) {
                        if (!session.active()) return;
                        recipient = session.recipient;
                    }
                    // Prepare and publish the whole selection before this monitor (lock order:
                    // mPm, then this). Every grant participant is rechecked by the F11
                    // foundation; a refusal throws and the selection is abandoned.
                    PublishedGrants grants = PublishedGrants.NONE;
                    if (result != null && recipient != null) {
                        grants = publishUriGrants(result.prepare(mAm.uriGrants(), provider,
                                recipient.info.packageName), "Document picker URI grants");
                    }
                    try {
                        synchronized (ActivityTaskManagerService.this) {
                            if (!session.active()) return;
                            // Tied to the receiving Activity, as its own grants.
                            if (grants.owner() != null) {
                                if (session.recipient != recipient || isActivityRetired(recipient)
                                        || recipient.finishing) return;
                                mAm.uriGrants().transferOwner(grants.owner(), recipient.token);
                            }
                            accepted = true;
                        }
                    } finally {
                        if (!accepted) revokeActivityResultGrants(grants);
                    }
                } catch (java.io.IOException | RuntimeException | LinkageError failure) {
                    SystemServer.log("document-picker: request failed: " + failure);
                } finally {
                    try {
                        if (!accepted && result != null) result.abandon();
                    } finally {
                        try { finishDocumentPicker(session, accepted && result != null ? result.intent : null); }
                        finally { Binder.restoreCallingIdentity(identity); }
                    }
                }
            }, "document-picker");
            worker.setDaemon(true);
            worker.start();
            return ActivityManager.START_SUCCESS;
        } catch (RuntimeException | Error failure) {
            finishDocumentPicker(session, null);
            throw failure;
        }
    }

    private void finishDocumentPicker(DocumentSession session, Intent result) {
        boolean deliver, resumeCovered = false;
        synchronized (this) {
            deliver = session.active();
            if (!mDocumentPickers.remove(session.key, session)) return;
            ActivityRecord covered = session.covered;
            if (covered != null && --covered.nativeUiCount == 0 && covered.resumeAfterNativeUi
                    && covered.state != State.PAUSING) {
                covered.resumeAfterNativeUi = false;
                resumeCovered = !covered.finishing && covered.state != State.DESTROYED
                        && mActivities.contains(covered) && activityEnabled(covered)
                        && covered.app == session.coveredProcess && covered.app != null
                        && session.liveProcess(covered.app)
                        && topOf(covered.taskId) == covered && !mHiddenTasks.contains(covered.taskId);
            }
            updateIdle();
            notifyAll();
        }
        if (deliver && session.recipient != null) deliverResult(session.recipient, session.resultWho,
                session.requestCode, result == null ? android.app.Activity.RESULT_CANCELED
                        : android.app.Activity.RESULT_OK, result);
        if (resumeCovered) { realStartActivity(session.covered); resume(session.covered); }
        updateTopResumed();
    }

    /** The auth service that confirms ACTION_CONFIRM_DEVICE_CREDENTIAL (ADR 0091). */
    void setAuthService(AuthService auth) {
        mAuth = auth;
    }

    /** Lets the server start app processes on demand ({@link #startProcess}). */
    void setProcessStarter(ProcessStarter starter) {
        mStarter = starter;
    }

    // --- IActivityTaskManager --------------------------------------------------------

    @Override
    public IActivityClientController getActivityClientController() {
        return mClient.asInterface();
    }

    @Override
    public int startActivity(IApplicationThread caller, String callingPackage,
            String callingFeatureId, Intent intent, String resolvedType, IBinder resultTo,
            String resultWho, int requestCode, int flags, ProfilerInfo profilerInfo,
            Bundle options) {
        return startActivityAsUser(caller, callingPackage, callingFeatureId, intent,
                resolvedType, resultTo, resultWho, requestCode, flags, profilerInfo, options, 0);
    }

    @Override
    public int startActivityIntentSender(IApplicationThread caller, IIntentSender target,
            IBinder allowlistToken, Intent fillIn, String resolvedType, IBinder resultTo,
            String resultWho, int requestCode, int flagsMask, int flagsValues, Bundle options) {
        final ProcessRecord process;
        final ActivityRecord source;
        final ApkPackage callerCode;
        synchronized (this) {
            process = callerProcess(Binder.getCallingPid());
            if (process == null || process.exiting || !process.ready || caller == null
                    || process.thread == null || !process.thread.asBinder().equals(caller.asBinder())) {
                throw new SecurityException("IntentSender must come from an attached application thread");
            }
            mAm.callers().requirePackage(process.packageName);
            callerCode = mPm.get(process.packageName);
            source = resultTo == null ? null : forToken(resultTo);
            if (callerCode == null || mPm.isRemovalPending(process.packageName)
                    || resultTo != null && (source == null || source.app != process || source.finishing
                        || source.state == State.DESTROYED) || requestCode >= 0 && source == null) {
                throw new SecurityException("IntentSender result must belong to its live caller activity");
            }
        }
        java.util.function.BooleanSupplier callerLive = () -> {
            synchronized (ActivityTaskManagerService.this) {
                return mProcesses.contains(process) && !process.exiting
                        && mPm.get(process.packageName) == callerCode && !mPm.isRemovalPending(process.packageName)
                        && (source == null || source.app == process && mActivities.contains(source)
                            && !source.finishing && source.state != State.DESTROYED);
            }
        };
        return mAm.pendingIntents().sendActivity(target, fillIn, resolvedType, options,
                (creator, intents, types, creatorLive, shareIdentity, mergedOptions) -> {
            // URI grant authority cannot be added through flagsMask, including for
            // an otherwise immutable capability. The ordinary fill-in policy stays
            // in PendingIntents alongside one-shot and creator-generation checks.
            int mask = flagsMask & ~Intent.IMMUTABLE_FLAGS;
            Intent intent = intents[intents.length - 1];
            intent.setFlags((intent.getFlags() & ~mask) | (flagsValues & mask));
            Bundle launchOptions = activityOptions(mergedOptions, shareIdentity);
            ProcessRecord previous = mVerifiedIntentSenderSource.get();
            mVerifiedIntentSenderSource.set(source == null ? null : process);
            try {
                if (intents.length > 1) {
                    return withVerifiedCreator(creator, creatorLive, callerLive,
                            () -> startActivities(null, creator, null, intents, types, resultTo, launchOptions, 0));
                }
                return startActivityForVerifiedCreator(creator, intent, types[0],
                        creatorLive, resultTo, resultWho, requestCode, launchOptions, callerLive);
            } finally {
                if (previous == null) mVerifiedIntentSenderSource.remove();
                else mVerifiedIntentSenderSource.set(previous);
            }
        }, flagsMask, flagsValues);
    }

    @Override
    public int startActivityAsUser(IApplicationThread caller, String callingPackage,
            String callingFeatureId, Intent intent, String resolvedType, IBinder resultTo,
            String resultWho, int requestCode, int flags, ProfilerInfo profilerInfo,
            Bundle options, int userId) {
        if (userId != 0) throw new SecurityException("Only user 0 is available");
        if (mVerifiedCreator.get() == null && mAm != null) {
            boolean system = mAm.callers().isSystem();
            checkLaunchTaskOptions(options, mPm,
                    system ? callingPackage : mAm.callers().requirePackage(callingPackage), system);
        }
        ActivityRecord[] started = new ActivityRecord[1];
        return start(caller, intent, resolvedType, callingPackage, resultTo, resultWho,
                requestCode, launchTaskId(options), shareIdentity(options), started);
    }

    /** ActivityOptions.setLaunchTaskId of a start's options, or -1. */
    private static int launchTaskId(Bundle options) {
        if (options == null) return -1;
        try {
            return android.app.ActivityOptions.fromBundle(options).getLaunchTaskId();
        } catch (RuntimeException e) {
            return -1;
        }
    }

    private static boolean shareIdentity(Bundle options) {
        return options != null && android.app.ActivityOptions.fromBundle(options).isShareIdentityEnabled();
    }

    /** SafeActivityOptions checks task-placement authority for each options supplier. */
    static void checkLaunchTaskOptions(Bundle options, PackageManagerService packages,
            String packageName, boolean system) {
        if (options == null || android.app.ActivityOptions.fromBundle(options).getLaunchTaskId()
                == ActivityTaskManager.INVALID_TASK_ID || system) return;
        if (packageName == null || packages.permissions().checkPermission(packageName,
                "android.permission.START_TASKS_FROM_RECENTS") != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("launchTaskId requires START_TASKS_FROM_RECENTS");
        }
    }

    private static Bundle activityOptions(Bundle options, boolean shareIdentity) {
        android.app.ActivityOptions parsed = options == null
                ? android.app.ActivityOptions.makeBasic() : android.app.ActivityOptions.fromBundle(options);
        return parsed.setShareIdentityEnabled(shareIdentity).toBundle();
    }

    /**
     * ActivityStartController.startActivities: publish history before realizing the
     * visible activities. In an opaque stack only the final activity is created;
     * Back realizes each preceding record when it first becomes visible.
     */
    @Override
    public int startActivities(IApplicationThread caller, String callingPackage,
            String callingFeatureId, Intent[] intents, String[] resolvedTypes, IBinder resultTo,
            Bundle options, int userId) {
        java.util.Objects.requireNonNull(intents, "intents is null");
        java.util.Objects.requireNonNull(resolvedTypes, "resolvedTypes is null");
        if (resolvedTypes.length != intents.length) {
            throw new IllegalArgumentException("intents are length different than resolvedTypes");
        }
        if (userId != 0) throw new SecurityException("Only user 0 is available");
        // Validate descriptors before publishing any activity, as AOSP does.
        List<Intent> members = new ArrayList<>(intents.length);
        List<String> memberTypes = new ArrayList<>(intents.length);
        for (int index = 0; index < intents.length; index++) {
            Intent intent = intents[index];
            if (intent == null) continue;
            if (intent.hasFileDescriptors()) {
                throw new IllegalArgumentException("File descriptors passed in Intent");
            }
            members.add(new Intent(intent));
            memberTypes.add(resolvedTypes[index]);
        }
        // PendingIntents separately checks the original creator and sender option
        // suppliers before dispatch clears Binder identity. Direct calls check here.
        if (mVerifiedCreator.get() == null) {
            boolean system = mAm != null && mAm.callers().isSystem();
            checkLaunchTaskOptions(options, mPm,
                    system ? callingPackage : mAm.callers().requirePackage(callingPackage), system);
        }
        return startActivityBatch(caller, callingPackage, members, memberTypes.toArray(String[]::new),
                resultTo, resultTo, options == null ? null : new Bundle(options), 0,
                new ActivityRecord[1], null, null);
    }

    /** A pending native review suspends only this suffix, never the global launch monitor. */
    private int startActivityBatch(IApplicationThread caller, String callingPackage,
            List<Intent> members, String[] resolvedTypes, IBinder initialSource, IBinder nextSource,
            Bundle options,
            int first, ActivityRecord[] created, LegacyReviewLaunch prepared, ReviewAdmission admission) {
        Object batchOwner = new Object();
        java.util.LinkedHashSet<Integer> tasks = new java.util.LinkedHashSet<>();
        String creator = mVerifiedCreator.get();
        ApkPackage creatorCode = creator == null ? null : mPm.get(creator);
        int sourceUid = creatorCode != null ? creatorCode.uid()
                : creator != null ? android.os.Process.SYSTEM_UID : Binder.getCallingUid();
        final boolean sharedIdentity = shareIdentity(options);
        LegacyReviewLaunch blocked = null;
        int blockedIndex = -1;
        int status = ActivityManager.START_SUCCESS;
        synchronized (this) { mStackPublications++; }
        try {
            synchronized (mLaunchLock) {
                for (int i = first; i < members.size(); i++) {
                    Intent member = members.get(i);
                    created[0] = null;
                    StackLaunch previous = mStackLaunch.get();
                    mStackLaunch.set(new StackLaunch(member, batchOwner));
                    int result;
                    try {
                        result = i == first && prepared != null ? prepared.publish.applyAsInt(admission)
                                : start(caller, member, resolvedTypes[i], callingPackage,
                                        nextSource, null, -1, i == members.size() - 1 ? launchTaskId(options) : -1,
                                        i == members.size() - 1 && sharedIdentity, created);
                    } catch (LegacyReviewLaunch pending) {
                        blocked = pending;
                        blockedIndex = i;
                        break;
                    } finally {
                        if (previous == null) mStackLaunch.remove(); else mStackLaunch.set(previous);
                    }
                    if (created[0] != null) tasks.add(created[0].taskId);
                    if (result < ActivityManager.START_SUCCESS) { status = result; break; }
                    ActivityRecord activity = created[0];
                    if (activity != null && activity.info.applicationInfo.uid == sourceUid) {
                        nextSource = activity.token;
                    } else {
                        nextSource = initialSource;
                        if (i + 1 < members.size()) members.get(i + 1).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    }
                }
            }
        } finally {
            synchronized (this) {
                mStackPublications--;
                for (ActivityRecord record : mActivities) {
                    if (record.batchOwner == batchOwner) {
                        record.batchOwner = null;
                        // A published prefix is already accepted history. A later
                        // consent or creator change must not erase its records.
                        record.sourceLifetime = null;
                        tasks.add(record.taskId);
                    }
                    if (mStackPublications == 0 && record.deferredHistory) tasks.add(record.taskId);
                }
                if (!tasks.isEmpty()) notifyTaskStackChangedLocked();
            }
            for (int task : tasks) realizeTaskHistory(task);
        }
        if (blocked == null) return status;
        final LegacyReviewLaunch pending = blocked;
        final int resumeAt = blockedIndex;
        final IBinder resumeSource = nextSource;
        return showLegacyReview(pending, accepted -> withVerifiedCreator(pending.creator,
                pending.current, null, () -> startActivityBatch(null, callingPackage, members,
                        resolvedTypes, initialSource, resumeSource, options, resumeAt, created,
                        pending, accepted)));
    }

    /** Scoped only to this exact member Intent: reentrant starts cannot inherit the batch. */
    private static final class StackLaunch {
        final Intent intent;
        final Object owner;
        StackLaunch(Intent intent, Object owner) {
            this.intent = intent;
            this.owner = owner;
        }
    }
    private final ThreadLocal<StackLaunch> mStackLaunch = new ThreadLocal<>();
    private final Object mLaunchLock = new Object();
    private int mStackPublications; // Guarded by this; callbacks cannot realize a half-published stack.
    private final java.util.LinkedHashSet<Integer> mHistoryToRealize = new java.util.LinkedHashSet<>();
    private boolean mRealizingHistory; // Drain reentrant lifecycle work without recursive launches.

    @Override
    public WaitResult startActivityAndWait(IApplicationThread caller, String callingPackage,
            String callingFeatureId, Intent intent, String resolvedType, IBinder resultTo,
            String resultWho, int requestCode, int flags, ProfilerInfo profilerInfo,
            Bundle options, int userId) {
        ActivityRecord[] started = new ActivityRecord[1];
        int code = startAwaitingReview(caller, intent, resolvedType, callingPackage, resultTo,
                resultWho, requestCode, launchTaskId(options), shareIdentity(options), started);
        return waitForStarted(code, started[0]);
    }

    /** Read the stored capability on the server and retain its publisher through resolution. */
    GesherService.LaunchResult startShortcutForHost(String pkg, String key) {
        if (mAm == null || !mAm.callers().isSystem()) throw new SecurityException("Host shortcut launch required");
        final ApkPackage owner = mPm.get(pkg);
        if (owner == null || mPm.isRemovalPending(pkg)) throw new SecurityException("Shortcut publisher unavailable");
        Intent intent = com.gesher.app.shell.AppShell.dynamicShortcutIntent(pkg, key, owner.codeIdentity());
        java.util.function.BooleanSupplier previous = mVerifiedLifetime.get();
        String previousCreator = mVerifiedCreator.get();
        long identity = Binder.clearCallingIdentity();
        mVerifiedCreator.set(pkg);
        mVerifiedLifetime.set(() -> mPm.get(pkg) == owner && !mPm.isRemovalPending(pkg)
                && (previous == null || previous.getAsBoolean()));
        try {
            Runnable before = mBeforeShortcutResolution;
            if (before != null) before.run();
            return startActivityForHost(intent);
        }
        finally {
            if (previous == null) mVerifiedLifetime.remove(); else mVerifiedLifetime.set(previous);
            if (previousCreator == null) mVerifiedCreator.remove(); else mVerifiedCreator.set(previousCreator);
            Binder.restoreCallingIdentity(identity);
        }
    }

    /** The host launcher receives authority for this actual launch, never a claimed process name. */
    GesherService.LaunchResult startActivityForHost(Intent intent) {
        if (mAm == null || !mAm.callers().isSystem()) throw new SecurityException("Host launch required");
        if (intent == null) throw new IllegalArgumentException("Missing launch intent");
        ActivityRecord[] started = new ActivityRecord[1];
        String creator = mVerifiedCreator.get();
        int code = startAwaitingReview(null, new Intent(intent), intent.getType(),
                creator == null ? "com.gesher.launcher" : creator, null, null, 0, -1, false, started);
        ActivityRecord record = started[0];
        WaitResult result = waitForStarted(code, record);
        ProcessExitStatus.Generation generation;
        int task;
        synchronized (this) {
            generation = record == null ? null : record.launchGeneration;
            task = record == null ? -1 : record.taskId;
        }
        return new GesherService.LaunchResult(result, task,
                new LaunchExitReceipt(mExitStatus, generation, mAm.callers()));
    }

    /** A receipt retains no ActivityRecord or Intent, only the captured OS-start generation. */
    private static final class LaunchExitReceipt extends Binder {
        private final ProcessExitStatus status;
        private final ProcessExitStatus.Generation generation;
        private final CallerIdentity callers;
        LaunchExitReceipt(ProcessExitStatus status, ProcessExitStatus.Generation generation,
                CallerIdentity callers) {
            super(GesherService.EXIT_DESCRIPTOR);
            this.status = status; this.generation = generation; this.callers = callers;
        }
        @Override protected boolean onTransact(int code, android.os.Parcel data,
                android.os.Parcel reply, int flags) throws RemoteException {
            if (code != GesherService.EXIT_STATUS) return super.onTransact(code, data, reply, flags);
            data.enforceInterface(GesherService.EXIT_DESCRIPTOR);
            if (!callers.isSystem()) throw new SecurityException("Host exit receipt required");
            data.enforceNoDataAvail();
            if (reply == null) throw new IllegalArgumentException("Exit reply required");
            ProcessExitStatus.Snapshot snapshot = status.snapshot(generation);
            int state = snapshot.state == ProcessExitStatus.State.STARTING ? GesherService.EXIT_STARTING
                    : snapshot.state == ProcessExitStatus.State.RUNNING ? GesherService.EXIT_RUNNING
                    : snapshot.state == ProcessExitStatus.State.FINISHED ? GesherService.EXIT_FINISHED
                    : GesherService.EXIT_UNAVAILABLE;
            reply.writeNoException(); reply.writeInt(state); reply.writeBoolean(snapshot.hasExitCode);
            reply.writeInt(snapshot.exitCode); return true;
        }
    }

    private WaitResult waitForStarted(int code, ActivityRecord r) {
        WaitResult result = new WaitResult(); result.result = code;
        if (r == null) return result;
        result.who = r.component();
        result.launchState = WaitResult.LAUNCH_STATE_COLD;
        long deadline = SystemClock.uptimeMillis() + WAIT_TIMEOUT_MS;
        synchronized (this) {
            // ActivityTaskSupervisor.waitActivityVisibleOrLaunched: until the launch is
            // complete, or it went away (cleanupActivity). Android completes it when the
            // activity's windows are drawn (ActivityRecord.onWindowsDrawn ->
            // reportActivityLaunched), not when its main thread is idle: an app that keeps
            // its looper busy (a map that posts frame after frame) is never idle, yet has
            // launched. Here: its first frame was drawn in its process, or else it is idle
            // (no window drawn: a headless process). A trampoline (a launcher activity that
            // starts the app's real one and stays below it, stopped, never drawn or idle)
            // completes the launch with that activity: one started after it in its task
            // that has launched (Android's launch transition ends when the task's windows
            // are drawn).
            while (!launched(r) && r.state != State.DESTROYED && launchedAbove(r) == null) {
                long left = deadline - SystemClock.uptimeMillis();
                if (left <= 0) {
                    result.timeout = true;
                    break;
                }
                try {
                    wait(left);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            // A rejected native start or unexpected process death before the activity
            // drew or was idle is different from an activity deliberately finishing in
            // onCreate.
            if (r.launchFailed && !launched(r) && launchedAbove(r) == null) {
                result.result = ActivityManager.START_CANCELED;
            }
        }
        result.totalTime = SystemClock.uptimeMillis() - r.startTime;
        return result;
    }

    /** Its launch is complete: a window drawn, or idle. Guarded by this. */
    private static boolean launched(ActivityRecord r) {
        return r.drawn || r.idle;
    }

    /**
     * An activity started after {@code r} in its task that has launched ({@link #launched}),
     * or null. Guarded by this.
     */
    private ActivityRecord launchedAbove(ActivityRecord r) {
        for (int i = mActivities.size() - 1; i >= 0; i--) {
            ActivityRecord a = mActivities.get(i);
            if (a != r && a.taskId == r.taskId && launched(a) && a.state != State.DESTROYED
                    && a.startOrder > r.startOrder) {
                return a;
            }
        }
        return null;
    }

    @Override
    public boolean removeTask(int taskId) {
        List<ActivityRecord> toFinish = new ArrayList<>();
        Intent removedBase;
        synchronized (this) {
            for (ActivityRecord r : mActivities) {
                if (r.taskId == taskId && !r.finishing) toFinish.add(r);
            }
            removedBase = removedTaskBaseLocked(taskId);
        }
        if (toFinish.isEmpty()) return false;
        SystemServer.log("removing task " + taskId);
        java.util.Collections.reverse(toFinish);
        // Retire the complete history before a fast pause callback can expose
        // and instantiate a parent from the task being removed.
        boolean removed = finishTogether(toFinish.get(0), toFinish, "remove-task",
                android.app.Activity.RESULT_CANCELED, null);
        if (removed) cleanUpServicesForRemovedTask(removedBase);
        return removed;
    }

    /**
     * Guarded by this. The base intent, with its component, that a removed task's started
     * services get in onTaskRemoved; null when the task has no record.
     */
    private Intent removedTaskBaseLocked(int taskId) {
        AppTaskRecord task = mAppTasks.get(taskId);
        if (task == null || task.baseComponent == null) return null;
        Intent base = new Intent(task.baseIntent);
        base.setComponent(task.baseComponent);
        return base;
    }

    /**
     * ActivityTaskSupervisor.cleanUpRemovedTask: after a task is removed (not when its
     * last Activity merely finishes), the package's started services are stopped
     * (stopWithTask) or told (onTaskRemoved). Without this a media service kept playing
     * after the window's X, until its process was ended from Task Manager (#798).
     */
    private void cleanUpServicesForRemovedTask(Intent base) {
        ActivityManagerService am = mAm;
        if (base == null || am == null) return;
        mRemovedTaskServices.execute(() -> {
            try { am.cleanUpServicesForRemovedTask(base); }
            catch (RuntimeException e) { SystemServer.log("removed-task service cleanup failed: " + e); }
        });
    }

    /** Metadata retained for a task, rather than whichever activity happens to be at its base. */
    private static final class AppTaskRecord {
        final int id;
        final ApkPackage owner;
        final WindowContainerToken token;
        Intent baseIntent;
        ComponentName baseComponent;
        String affinity;
        IBinder handle;
        long lastActiveTime;

        AppTaskRecord(ActivityRecord root) {
            id = root.taskId;
            owner = root.targetCode;
            token = root.taskToken;
            updateBase(root);
        }

        void updateBase(ActivityRecord root) {
            baseIntent = new Intent(root.intent);
            baseIntent.setSourceBounds(null);
            baseIntent.setSelector(null);
            if ((root.info.flags & ActivityInfo.FLAG_EXCLUDE_FROM_RECENTS) != 0) {
                baseIntent.addFlags(Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS);
            }
            baseComponent = root.component();
            affinity = root.info.taskAffinity;
        }

        boolean matchesAffinity(int uid, String candidate) {
            return owner.uid() == uid && candidate.equals(affinity);
        }

        boolean available(PackageManagerService packages) {
            return owner == packages.get(owner.packageName)
                    && !packages.isRemovalPending(owner.packageName);
        }
    }

    @Override
    public List<IBinder> getAppTasks(String callingPackage) {
        Objects.requireNonNull(callingPackage, "callingPackage");
        String owner = mAm.callers().requirePackage(callingPackage);
        List<IBinder> result = new ArrayList<>();
        synchronized (this) {
            Set<Integer> live = new HashSet<>();
            for (ActivityRecord activity : mActivities) {
                if (isLiveTaskActivity(activity)) live.add(activity.taskId);
            }
            for (int i = mTaskOrder.size() - 1; i >= 0; i--) {
                AppTaskRecord task = mAppTasks.get(mTaskOrder.get(i));
                if (task != null && owner.equals(task.owner.packageName)
                        && live.contains(task.id) && task.available(mPm)) {
                    if (task.handle == null) task.handle = new OwnedAppTask(task);
                    result.add(task.handle);
                }
            }
        }
        return result;
    }

    @Override
    public ParceledListSlice<ActivityManager.RecentTaskInfo> getRecentTasks(int maxNum, int flags,
            int userId) {
        boolean system = mAm.callers().isSystem();
        String owner = system ? null : mAm.callers().callerPackage();
        if (userId != UserHandle.USER_SYSTEM && userId != UserHandle.USER_CURRENT
                && userId != UserHandle.USER_CURRENT_OR_SELF) {
            if (!system) throw new SecurityException("Recents are only available for the calling user");
            return ParceledListSlice.emptyList();
        }
        if (maxNum <= 0) return ParceledListSlice.emptyList();
        List<ActivityManager.RecentTaskInfo> result = new ArrayList<>();
        synchronized (this) {
            Map<Integer, TaskActivities> activities = new HashMap<>();
            for (ActivityRecord activity : mActivities) {
                if (isLiveTaskActivity(activity)) {
                    activities.computeIfAbsent(activity.taskId, ignored -> new TaskActivities()).add(activity);
                }
            }
            for (int i = mTaskOrder.size() - 1; i >= 0 && result.size() < maxNum; i--) {
                AppTaskRecord task = mAppTasks.get(mTaskOrder.get(i));
                if (task == null || !task.available(mPm)
                        || !system && !owner.equals(task.owner.packageName)) continue;
                TaskActivities members = activities.get(task.id);
                if (members == null) continue;
                if ((flags & ActivityManager.RECENT_WITH_EXCLUDED) == 0
                        && (task.baseIntent.getFlags() & Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS) != 0
                        && !taskVisibleLocked(members.top)) continue;
                result.add(recentTaskInfoLocked(task, members, true, system));
            }
        }
        return new ParceledListSlice<>(result);
    }

    private static boolean isLiveTaskActivity(ActivityRecord activity) {
        return !activity.finishing && activity.state != State.DESTROYED;
    }

    private static final class TaskActivities {
        ActivityRecord base;
        ActivityRecord top;
        int count;

        void add(ActivityRecord record) {
            if (base == null) base = record;
            top = record;
            count++;
        }
    }

    /** Guarded by this. App callers only receive component details from their own package. */
    private ActivityManager.RecentTaskInfo recentTaskInfoLocked(AppTaskRecord task,
            TaskActivities members, boolean stripExtras, boolean showForeignActivities) {
        ActivityRecord base = members.base;
        ActivityRecord top = members.top;
        ActivityManager.RecentTaskInfo info = new ActivityManager.RecentTaskInfo();
        info.taskId = info.id = info.persistentId = task.id;
        info.userId = UserHandle.USER_SYSTEM;
        info.effectiveUid = task.owner.uid();
        info.displayId = Display.DEFAULT_DISPLAY;
        info.isRunning = true;
        info.numActivities = members.count;
        info.baseIntent = stripExtras ? task.baseIntent.cloneFilter() : new Intent(task.baseIntent);
        info.baseIntent.setFlags(task.baseIntent.getFlags());
        info.realActivity = task.baseComponent;
        info.baseActivity = showForeignActivities || task.owner == base.targetCode
                ? base.component() : new ComponentName("", "");
        boolean canSeeTop = showForeignActivities || task.owner == top.targetCode;
        info.topActivity = canSeeTop ? top.component() : new ComponentName("", "");
        if (canSeeTop) {
            info.topActivityInfo = new ActivityInfo(top.info);
            if (top.info.applicationInfo != null) {
                info.topActivityInfo.applicationInfo = new ApplicationInfo(top.info.applicationInfo);
            }
        }
        info.isFocused = mTopResumed != null && mTopResumed.taskId == task.id
                && !mHiddenTasks.contains(task.id);
        info.isVisible = taskVisibleLocked(top);
        info.isVisibleRequested = !mHiddenTasks.contains(task.id);
        info.lastActiveTime = task.lastActiveTime;
        info.token = task.token;
        info.taskDescription = new ActivityManager.TaskDescription();
        int rotation = mTaskRotation.get(task.id, Surface.ROTATION_0);
        info.configuration.setTo(effectiveConfiguration(LocaleManagerService.configurationFor(
                task.owner.packageName), taskBoundsLocked(task.id), rotation));
        return info;
    }

    private boolean taskVisibleLocked(ActivityRecord top) {
        return top.app != null && !mHiddenTasks.contains(top.taskId) && switch (top.state) {
            case LAUNCHING, RESUMING, RESUMED, PAUSING, PAUSED, STARTED, STOPPING -> true;
            default -> false;
        };
    }

    private final class OwnedAppTask extends IAppTask.Stub
            implements com.gesher.app.window.AppWindowTasks.Local {
        private final AppTaskRecord mTask;

        OwnedAppTask(AppTaskRecord task) { mTask = task; }

        @Override public android.os.IInterface queryLocalInterface(String descriptor) {
            if (com.gesher.app.window.AppWindowTasks.DESCRIPTOR.equals(descriptor)) return this;
            return super.queryLocalInterface(descriptor);
        }

        @Override public boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                throws RemoteException {
            if (code != com.gesher.app.window.AppWindowTasks.FINISH_NON_MINIMIZED) {
                return super.onTransact(code, data, reply, flags);
            }
            data.enforceInterface(com.gesher.app.window.AppWindowTasks.DESCRIPTOR);
            data.enforceNoDataAvail();
            if (reply == null || (flags & IBinder.FLAG_ONEWAY) != 0) {
                throw new IllegalArgumentException("App-window close requires a reply");
            }
            boolean closed = finishFromAppWindow();
            reply.writeNoException();
            reply.writeBoolean(closed);
            return true;
        }

        private boolean checkCaller() {
            boolean system = mAm.callers().isSystem();
            if (!system) mAm.callers().requirePackage(mTask.owner.packageName);
            return system;
        }

        private void requireLiveTaskLocked() {
            if (!hasAppTaskLocked(mTask)) {
                throw new IllegalArgumentException("Unable to find task ID " + mTask.id);
            }
        }

        @Override public ActivityManager.RecentTaskInfo getTaskInfo() {
            boolean system = checkCaller();
            synchronized (ActivityTaskManagerService.this) {
                if (mAppTasks.get(mTask.id) != mTask || !mTask.available(mPm))
                    throw new IllegalArgumentException("Unable to find task ID " + mTask.id);
                TaskActivities members = new TaskActivities();
                for (ActivityRecord activity : mActivities) {
                    if (activity.taskId == mTask.id && isLiveTaskActivity(activity)) members.add(activity);
                }
                if (members.top == null) throw new IllegalArgumentException("Unable to find task ID " + mTask.id);
                return recentTaskInfoLocked(mTask, members, false, system);
            }
        }

        @Override public void setExcludeFromRecents(boolean exclude) {
            checkCaller();
            synchronized (ActivityTaskManagerService.this) {
                requireLiveTaskLocked();
                int original = mTask.baseIntent.getFlags();
                int updated = exclude ? original | Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS
                        : original & ~Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS;
                if (original != updated) {
                    mTask.baseIntent.setFlags(updated);
                    notifyTaskStackChangedLocked();
                }
            }
        }

        @Override public void finishAndRemoveTask() {
            checkCaller();
            synchronized (mLaunchLock) {
                synchronized (ActivityTaskManagerService.this) { requireLiveTaskLocked(); }
                if (!removeTask(mTask.id)) {
                    throw new IllegalArgumentException("Unable to find task ID " + mTask.id);
                }
            }
        }

        /** X closes other app tasks, but the user may have minimized one in another process. */
        @Override public boolean finishFromAppWindow() {
            checkCaller();
            synchronized (mLaunchLock) {
                List<ActivityRecord> selected = new ArrayList<>();
                Intent removedBase;
                synchronized (ActivityTaskManagerService.this) {
                    requireLiveTaskLocked();
                    if (userMinimized()) return false;
                    for (ActivityRecord activity : mActivities) {
                        if (activity.taskId == mTask.id && !activity.finishing) selected.add(activity);
                    }
                    removedBase = removedTaskBaseLocked(mTask.id);
                }
                if (selected.isEmpty()) return false;
                java.util.Collections.reverse(selected);
                // Recheck at the same lifecycle decision that marks every selected
                // Activity finishing. A minimize during result preparation wins.
                boolean closed = finishTogether(selected.get(0), selected, "app-window-close",
                        android.app.Activity.RESULT_CANCELED, null,
                        () -> hasAppTaskLocked(mTask) && !userMinimized());
                if (closed) cleanUpServicesForRemovedTask(removedBase);
                return closed;
            }
        }

        /** Guarded by ActivityTaskManagerService.this; app-covered is not user-minimized. */
        private boolean userMinimized() {
            return mHiddenTasks.contains(mTask.id) && !mAppHiddenTasks.contains(mTask.id);
        }

        @Override public void moveToFront(IApplicationThread appThread, String callingPackage) {
            boolean system = checkCaller();
            mAm.callers().requirePackage(callingPackage);
            if (!system && appThread != null) {
                ProcessRecord caller = callerProcess(Binder.getCallingPid());
                if (caller == null || caller.exiting || !caller.thread.asBinder().equals(appThread.asBinder())) {
                    throw new SecurityException("Unrecognized task caller thread");
                }
            }
            moveTaskToFront(mTask.id, mTask);
        }

        @Override public int startActivity(IBinder thread, String callingPackage, String callingFeatureId,
                Intent intent, String resolvedType, Bundle options) {
            boolean system = checkCaller();
            mAm.callers().requirePackage(callingPackage);
            IApplicationThread caller = IApplicationThread.Stub.asInterface(thread);
            if (caller == null) throw new IllegalArgumentException("Missing app thread");
            if (intent != null && intent.hasFileDescriptors()) {
                throw new IllegalArgumentException("File descriptors passed in Intent");
            }
            checkLaunchTaskOptions(options, mPm, callingPackage, system);
            return start(caller, intent, resolvedType, callingPackage, null, null,
                    -1, mTask.id, shareIdentity(options), new ActivityRecord[1], mTask);
        }

        @Override public void moveTaskTo(int displayId, Rect bounds, IRemoteCallback callback) {
            checkCaller();
            if (callback == null) return;
            int result;
            if (mAm.checkPermission("android.permission.REPOSITION_SELF_WINDOWS", Binder.getCallingPid(),
                    Binder.getCallingUid()) != PackageManager.PERMISSION_GRANTED) {
                result = TaskMoveRequestHandler.RESULT_FAILED_NO_PERMISSIONS;
            } else if (displayId != Display.DEFAULT_DISPLAY && displayId != Display.INVALID_DISPLAY) {
                result = TaskMoveRequestHandler.RESULT_FAILED_NONEXISTENT_DISPLAY;
            } else {
                // There is no Shell task-placement transition in the desktop backend.
                result = TaskMoveRequestHandler.RESULT_FAILED_BAD_STATE;
            }
            sendTaskResult(callback, TaskMoveRequestHandler.REMOTE_CALLBACK_RESULT_KEY, result);
        }

        @Override public void requestWindowingLayer(int layer, IRemoteCallback callback) {
            checkCaller();
            Objects.requireNonNull(callback, "callback");
            sendTaskResult(callback, TaskWindowingLayerRequestHandler.REMOTE_CALLBACK_RESULT_KEY,
                    TaskWindowingLayerRequestHandler.RESULT_FAILED_BAD_STATE);
        }
    }

    private boolean hasAppTaskLocked(AppTaskRecord task) {
        return mAppTasks.get(task.id) == task && task.available(mPm) && topOf(task.id) != null;
    }

    private static void sendTaskResult(IRemoteCallback callback, String key, int result) {
        Bundle data = new Bundle();
        data.putInt(key, result);
        try { callback.sendResult(data); } catch (RemoteException ignored) { }
    }

    @Override public void registerTaskStackListener(ITaskStackListener listener) {
        enforceTaskListenerPermission();
        mTaskListeners.register(Objects.requireNonNull(listener, "listener"));
    }

    @Override public void unregisterTaskStackListener(ITaskStackListener listener) {
        enforceTaskListenerPermission();
        mTaskListeners.unregister(Objects.requireNonNull(listener, "listener"));
    }

    private void enforceTaskListenerPermission() {
        if (!mAm.callers().isSystem() && mAm.checkPermission("android.permission.MANAGE_ACTIVITY_TASKS",
                Binder.getCallingPid(), Binder.getCallingUid()) != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("Task stack listeners require MANAGE_ACTIVITY_TASKS");
        }
    }

    /** Coalesce invalidations and deliver outside the lifecycle monitor. Guarded by this. */
    private void notifyTaskStackChangedLocked() {
        if (mTaskCallbackPending || mStackPublications != 0
                || mTaskListeners.getRegisteredCallbackCount() == 0) return;
        mTaskCallbackPending = true;
        mTaskCallbacks.execute(() -> {
            synchronized (this) { mTaskCallbackPending = false; }
            int count = mTaskListeners.beginBroadcast();
            try {
                for (int i = 0; i < count; i++) {
                    try { mTaskListeners.getBroadcastItem(i).onTaskStackChanged(); }
                    catch (RemoteException | RuntimeException e) {
                        SystemServer.log("Task stack listener failed: " + e);
                    }
                }
            } finally {
                mTaskListeners.finishBroadcast();
            }
        });
    }

    @Override
    public List<ActivityManager.RunningTaskInfo> getTasks(int maxNum,
            boolean filterOnlyVisibleRecents, boolean keepIntentExtra, int displayId) {
        List<ActivityManager.RunningTaskInfo> tasks = new ArrayList<>();
        if (maxNum <= 0 || (displayId != Display.INVALID_DISPLAY
                && displayId != Display.DEFAULT_DISPLAY)) return tasks;
        Map<Integer, ActivityManager.RunningTaskInfo> selected = new HashMap<>();
        synchronized (this) {
            // Select tasks by recency, but keep visiting the older activities of
            // selected tasks after the result cap is reached. Otherwise asking for
            // one task incorrectly makes its top activity its base and sole activity.
            for (int i = mActivities.size() - 1; i >= 0; i--) {
                ActivityRecord r = mActivities.get(i);
                if (r.state == State.DESTROYED) continue;
                ActivityManager.RunningTaskInfo t = selected.get(r.taskId);
                if (t != null) {
                    t.numActivities++;
                    t.baseActivity = r.component();
                    t.baseIntent = keepIntentExtra ? new Intent(r.intent)
                            : new Intent(r.intent).replaceExtras((Bundle) null);
                    continue;
                }
                if (tasks.size() >= maxNum) continue;
                t = new ActivityManager.RunningTaskInfo();
                t.taskId = r.taskId;
                t.id = r.taskId;
                t.baseActivity = r.component();
                t.topActivity = t.baseActivity;
                t.baseIntent = keepIntentExtra ? new Intent(r.intent)
                        : new Intent(r.intent).replaceExtras((Bundle) null);
                t.numActivities = 1;
                t.isRunning = r.app != null;
                t.displayId = Display.DEFAULT_DISPLAY;
                t.userId = 0;
                t.configuration.setTo(LocaleManagerService.configurationFor(r.info.packageName));
                t.token = r.taskToken;  // the task's window container (none of its own)
                tasks.add(t);
                selected.put(r.taskId, t);
            }
        }
        return tasks;
    }

    // --- starting --------------------------------------------------------------------

    /**
     * ActivityStarter, lite: resolves the intent, picks the task, delivers it to the top
     * activity (singleTop) or records a new activity, and starts it once the activity in
     * front is paused. Returns the ActivityManager.START_* code; {@code started[0]} is the
     * activity.
     */
    /** PendingIntent dispatch uses the validated creator, even when it has no process. */
    int startActivityForVerifiedCreator(String packageName, Intent intent, String resolvedType) {
        ApkPackage captured = mPm.get(packageName);
        return startActivityForVerifiedCreator(packageName, intent, resolvedType,
                () -> captured != null && mPm.get(packageName) == captured && !mPm.isRemovalPending(packageName));
    }
    int startActivityForVerifiedCreator(String packageName, Intent intent, String resolvedType,
            java.util.function.BooleanSupplier lifetime) {
        return startActivityForVerifiedCreator(packageName, intent, resolvedType, lifetime, false);
    }

    int startActivityForVerifiedCreator(String packageName, Intent intent, String resolvedType,
            java.util.function.BooleanSupplier lifetime, boolean shareIdentity) {
        return startActivityForVerifiedCreator(packageName, intent, resolvedType, lifetime,
                null, null, -1, activityOptions(null, shareIdentity));
    }

    private int startActivityForVerifiedCreator(String packageName, Intent intent, String resolvedType,
            java.util.function.BooleanSupplier lifetime, IBinder resultTo, String resultWho,
            int requestCode, Bundle options) {
        return startActivityForVerifiedCreator(packageName, intent, resolvedType, lifetime,
                resultTo, resultWho, requestCode, options, null);
    }

    private int startActivityForVerifiedCreator(String packageName, Intent intent, String resolvedType,
            java.util.function.BooleanSupplier lifetime, IBinder resultTo, String resultWho,
            int requestCode, Bundle options, java.util.function.BooleanSupplier publication) {
        return withVerifiedCreator(packageName, lifetime, publication,
                () -> start(null, intent, resolvedType, packageName, resultTo, resultWho, requestCode,
                        launchTaskId(options), shareIdentity(options), new ActivityRecord[1]));
    }

    int startActivitiesForVerifiedCreator(String packageName, Intent[] intents, String[] resolvedTypes,
            java.util.function.BooleanSupplier lifetime, Bundle options) {
        return withVerifiedCreator(packageName, lifetime, null, () -> intents.length == 1
                ? start(null, intents[0], resolvedTypes[0], packageName, null, null, -1,
                        launchTaskId(options), shareIdentity(options), new ActivityRecord[1])
                : startActivities(null, packageName, null, intents, resolvedTypes, null, options, 0));
    }

    private int withVerifiedCreator(String packageName, java.util.function.BooleanSupplier lifetime,
            java.util.function.BooleanSupplier publication, java.util.function.IntSupplier launch) {
        if (Binder.getCallingPid() != android.os.Process.myPid()
                || mPm.get(packageName) == null && !"android".equals(packageName)) {
            throw new SecurityException("Only a validated local capability may supply a creator");
        }
        if (lifetime == null || !lifetime.getAsBoolean()) throw new SecurityException("Delegated creator retired");
        if (publication != null && !publication.getAsBoolean()) {
            throw new SecurityException("IntentSender holder retired before acceptance");
        }
        String previous = mVerifiedCreator.get();
        java.util.function.BooleanSupplier oldLifetime = mVerifiedLifetime.get();
        java.util.function.BooleanSupplier oldPublication = mVerifiedPublication.get();
        mVerifiedCreator.set(packageName);
        mVerifiedLifetime.set(lifetime);
        mVerifiedPublication.set(publication);
        try {
            return launch.getAsInt();
        } finally {
            if (previous == null) mVerifiedCreator.remove(); else mVerifiedCreator.set(previous);
            if (oldLifetime == null) mVerifiedLifetime.remove(); else mVerifiedLifetime.set(oldLifetime);
            if (oldPublication == null) mVerifiedPublication.remove(); else mVerifiedPublication.set(oldPublication);
        }
    }

    private int requestPermissions(IApplicationThread caller, String callingPackage,
            Intent intent, IBinder resultToToken, String resultWho, int requestCode) {
        mAm.callers().requirePackage(callingPackage);
        final ActivityRecord source;
        final ProcessRecord process;
        final InProcessActivity standalone;
        final ApkPackage captured;
        synchronized (this) {
            source = forToken(resultToToken);
            if (source == null) {
                process = attachedProcessByPid(Binder.getCallingPid());
                if (!isCurrentInProcessApplication(process) || process.inProcessActivity == null
                        || process.inProcessActivity.token() != resultToToken || caller == null
                        || Binder.getCallingUid() != process.uid
                        || !caller.asBinder().equals(process.thread.asBinder())
                        || !process.packageName.equals(callingPackage)
                        || !process.inProcessActivity.active().getAsBoolean()) {
                    throw new SecurityException("Permission request must come from its own activity");
                }
                standalone = process.inProcessActivity;
                captured = process.packageCode;
            } else {
                if (source.app == null || source.finishing || source.state == State.DESTROYED
                        || caller == null || source.app.pid != Binder.getCallingPid()
                        || !caller.asBinder().equals(source.app.thread.asBinder())
                        || !source.info.packageName.equals(callingPackage)) {
                    throw new SecurityException("Permission request must come from its own activity");
                }
                process = source.app;
                standalone = null;
                captured = mPm.get(callingPackage);
            }
        }
        if (intent.getIntExtra(PackageManager.EXTRA_REQUEST_PERMISSIONS_DEVICE_ID, 0) != 0) {
            throw new SecurityException("Only the default permission device is supported");
        }
        mPermissionRequests.request(captured,
                intent.getStringArrayExtra(PackageManager.EXTRA_REQUEST_PERMISSIONS_NAMES), data -> {
                    if (standalone != null) {
                        standalone.handler().post(() -> {
                            synchronized (ActivityTaskManagerService.this) {
                                if (!isCurrentInProcessApplication(process)
                                        || process.inProcessActivity != standalone
                                        || process.packageCode != captured) return;
                            }
                            standalone.result().dispatch(standalone.token(), resultWho, requestCode, data);
                        });
                        return;
                    }
                    synchronized (ActivityTaskManagerService.this) {
                        if (source.app != process || source.finishing
                                || source.state == State.DESTROYED || !mActivities.contains(source)
                                || mPm.get(callingPackage) != captured) return;
                    }
                    deliverResult(source, resultWho, requestCode, android.app.Activity.RESULT_OK, data);
                });
        return ActivityManager.START_SUCCESS;
    }

    private record ActivityResultRoute(ActivityRecord recipient, String who, int requestCode) {}

    /** ActivityStarter's forward-result transfer. Caller holds the lifecycle monitor. */
    private ActivityResultRoute takeForwardResultLocked(ActivityRecord source) {
        ActivityRecord recipient = source.resultTo;
        if (recipient != null && isActivityRetired(recipient)) recipient = null;
        ActivityResultRoute route = new ActivityResultRoute(recipient, source.resultWho, source.requestCode);
        source.resultTo = null;
        if (recipient != null) {
            // A finishing trampoline may already have queued its result. Preserve
            // results from other children, even with identical who/request codes.
            final ActivityRecord target = recipient;
            target.pendingResults.removeIf(result -> {
                if (!(result instanceof PendingActivityResult pending) || pending.source != source
                        || result.mRequestCode != source.requestCode
                        || !java.util.Objects.equals(result.mResultWho, source.resultWho)) return false;
                target.callerState.remove(result.mCallerToken);  // never delivered
                return true;
            });
        }
        return route;
    }

    private void cancelActivityResult(ActivityResultRoute route) {
        if (route.recipient != null) deliverResult(route.recipient,
                new ResultInfo(route.who, route.requestCode, android.app.Activity.RESULT_CANCELED, null, null),
                null, null, null);
    }

    /**
     * The Settings window has its own lifetime, like an activity in the Settings
     * process. Retiring the caller or its activity must not release an open window's
     * device use. The coordinator releases this reservation after the host call exits.
     */
    private static final class ExactAlarmSettingsSession {
        final ActivityRecord covered, resultRecipient;
        final ProcessRecord coveredProcess;
        final AppTaskRecord task;
        final String resultWho;
        final int requestCode, taskId;

        ExactAlarmSettingsSession(ActivityRecord covered, AppTaskRecord task, ActivityResultRoute route) {
            this.covered = covered;
            coveredProcess = covered == null ? null : covered.app;
            this.task = task;
            this.resultRecipient = route == null ? null : route.recipient;
            this.resultWho = route == null ? null : route.who;
            this.requestCode = route == null ? -1 : route.requestCode;
            taskId = task == null ? -1 : task.id;
        }
    }

    /** Settings is opaque even when the covered task's top activity is translucent. Guarded by this. */
    private boolean exactAlarmSettingsCoversTask(int taskId) {
        AppTaskRecord task = mAppTasks.get(taskId);
        if (task == null || !hasAppTaskLocked(task)) return false;
        for (ExactAlarmSettingsSession session : mExactAlarmSettingsSessions) {
            if (session.task == task) return true;
        }
        return false;
    }

    private void finishExactAlarmSettings(ExactAlarmSettingsSession session, int activityResult) {
        synchronized (this) {
            // Completion, rejected submission and a synchronous executor failure may
            // meet here. Only the accepted reservation owns the release.
            if (!mExactAlarmSettingsSessions.remove(session)) return;
            ActivityRecord covered = session.covered;
            if (covered != null) {
                covered.exactAlarmSettings--;
                if (covered.exactAlarmSettings == 0 && covered.state != State.PAUSING) {
                    covered.resumeAfterExactAlarmSettings = false;
                }
            }
            updateIdle();
            notifyAll();
        }
        // A stopped recipient keeps its result for its own eventual resume. If its
        // process died, ordinary saved history/result rules still apply.
        try {
            if (session.resultRecipient != null) deliverResult(session.resultRecipient,
                    session.resultWho, session.requestCode, activityResult, null);
        } finally {
            try { restoreExactAlarmTask(session); }
            finally { updateTopResumed(); }
        }
    }

    private void restoreExactAlarmTask(ExactAlarmSettingsSession session) {
        // Result delivery can reenter and remove the task. Serialize restoration
        // with new launches and recheck its actual generation after that delivery.
        synchronized (mLaunchLock) {
            ActivityRecord restore = null;
            boolean restoreProcess = false;
            List<ActivityRecord> toStart;
            synchronized (this) {
                if (session.task == null || !hasAppTaskLocked(session.task)) return;
                if (!exactAlarmSettingsCoversTask(session.taskId) && !mHiddenTasks.contains(session.taskId)) {
                    ActivityRecord top = topOf(session.taskId);
                    if (top != null && top.state != State.PAUSING && activityEnabled(top)) {
                        if (top.app != null && top.chooserCoverCount == 0 && top.nativeUiCount == 0) restore = top;
                        else if (top.app == null && !mTaskOrder.isEmpty()
                                && mTaskOrder.get(mTaskOrder.size() - 1) == session.taskId) {
                            restore = top;
                            restoreProcess = true;
                        }
                    }
                }
                toStart = starting();
                toStart.removeIf(activity -> activity.taskId != session.taskId);
                toStart.remove(restore);
            }
            if (restoreProcess) moveTaskToFront(session.taskId, session.task);
            else if (restore != null) { realStartActivity(restore); resume(restore); }
            for (ActivityRecord activity : toStart) makeVisible(activity);
            synchronized (this) {
                if (!hasAppTaskLocked(session.task)) return;
            }
            realizeTaskHistory(session.taskId);
        }
    }

    private int requestExactAlarmAccess(Intent intent, String callingPackage,
            IBinder resultToToken, String resultWho, int requestCode, int launchTaskId,
            AppTaskRecord requiredTask) {
        boolean deviceAdmin = DeviceAdminRequests.handles(intent, intent.getType());
        String target = deviceAdmin ? null : ExactAlarmAccessRequests.target(intent);
        if (!(deviceAdmin ? mPm.deviceAdminRequests().available() : mExactAlarmRequests.available())) return ActivityManager.START_INTENT_NOT_RESOLVED;
        final ActivityRecord origin;
        final ActivityRecord covered;
        final ExactAlarmSettingsSession session;
        final boolean cancelResult;
        final boolean cancelEnrollment;
        final ActivityResultRoute resultRoute;
        List<ActivityRecord> toStop = new ArrayList<>();
        boolean pauseCovered = false;
        synchronized (this) {
            if (requiredTask != null && !hasAppTaskLocked(requiredTask)) return ActivityManager.START_CANCELED;
            ProcessRecord callerProcess = callerProcess(Binder.getCallingPid());
            origin = resultToToken == null ? null : forToken(resultToToken);
            boolean delegatedResult = mVerifiedCreator.get() != null;
            boolean forward = origin != null && (intent.getFlags() & Intent.FLAG_ACTIVITY_FORWARD_RESULT) != 0;
            if (resultToToken != null && (origin == null || origin.app == null
                    || !delegatedResult && (origin.app != callerProcess || callerProcess == null)
                    || origin.finishing && !forward || origin.state == State.DESTROYED
                    || !activityCodeCurrent(origin))) {
                throw new SecurityException("Settings result must belong to its live caller activity");
            }
            if (forward && requestCode >= 0) return ActivityManager.START_FORWARD_AND_REQUEST_CONFLICT;
            if (mExactAlarmSettingsSessions.size() >= 16) return ActivityManager.START_CANCELED;
            resultRoute = forward ? takeForwardResultLocked(origin)
                    : new ActivityResultRoute(origin != null && requestCode >= 0 ? origin : null, resultWho, requestCode);
            boolean newTask = requiredTask == null && origin == null
                    || (intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                    || origin != null && origin.info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE
                    || resultRoute.recipient == null && (intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0;
            cancelEnrollment = deviceAdmin && newTask;
            cancelResult = resultRoute.recipient != null && newTask;
            int taskId = launchTaskId >= 0 && topOf(launchTaskId) != null ? launchTaskId
                    : !newTask ? origin.taskId : -1;
            // ActivityStarter selects the source task; TaskFragment pauses that
            // task's resumed activity. The result recipient can be stopped below it.
            covered = taskId >= 0 ? topOf(taskId) : focusedTaskTopLocked();
            AppTaskRecord coveredTask = covered == null ? null : mAppTasks.get(covered.taskId);
            if (covered != null && (coveredTask == null || !hasAppTaskLocked(coveredTask))) {
                return ActivityManager.START_CANCELED;
            }
            session = new ExactAlarmSettingsSession(covered, coveredTask, newTask ? null : resultRoute);
            if (taskId >= 0) {
                mHiddenTasks.remove(taskId);
                focusTaskLocked(taskId);
            }
            if (covered != null) {
                covered.exactAlarmSettings++;
                pauseCovered = covered.state == State.RESUMED || covered.state == State.RESUMING
                        || covered.state == State.LAUNCHING;
                covered.resumeAfterExactAlarmSettings = true;
                for (ActivityRecord activity : mActivities) {
                    if (activity.taskId == covered.taskId && !activity.finishing && activity.app != null
                            && (activity.state == State.PAUSED || activity.state == State.STARTED)) {
                        toStop.add(activity);
                    }
                }
            }
            mExactAlarmSettingsSessions.add(session);
            updateIdle();
        }
        java.util.function.IntConsumer complete = result -> finishExactAlarmSettings(session, result);
        try {
            // A new-task launch has no result dependency on its originator (AOSP
            // ActivityStarter.sendNewTaskResultRequestIfNeeded).
            if (cancelResult) cancelActivityResult(resultRoute);
            if (pauseCovered) pause(covered, false,
                    (intent.getFlags() & Intent.FLAG_ACTIVITY_NO_USER_ACTION) == 0);
            for (ActivityRecord activity : toStop) stop(activity);
            updateTopResumed();
            // Enrollment requires an existing activity task. Check the actual
            // route too: a direct Binder caller can omit the NEW_TASK flag.
            if (cancelEnrollment) {
                complete.accept(android.app.Activity.RESULT_CANCELED);
                return ActivityManager.START_SUCCESS;
            }
            Runnable beforeOpen = () -> {
                // Preserve pause-before-Settings ordering without holding a Binder
                // transaction open. Android also bounds a missing pause acknowledgment.
                if (covered == null) return;
                synchronized (ActivityTaskManagerService.this) {
                    long until = SystemClock.uptimeMillis() + 500;
                    while (covered.app == session.coveredProcess && session.coveredProcess != null
                            && !session.coveredProcess.exiting && covered.state == State.PAUSING) {
                        long left = until - SystemClock.uptimeMillis();
                        if (left <= 0) break;
                        try { ActivityTaskManagerService.this.wait(left); }
                        catch (InterruptedException interrupted) { Thread.currentThread().interrupt(); break; }
                    }
                }
            };
            boolean queued = deviceAdmin ? mPm.deviceAdminRequests().request(intent, beforeOpen, complete)
                    : mExactAlarmRequests.request(target, beforeOpen, complete);
            if (!queued) { complete.accept(android.app.Activity.RESULT_CANCELED); return ActivityManager.START_CANCELED; }
            return ActivityManager.START_SUCCESS;
        } catch (RuntimeException | Error failure) {
            complete.accept(android.app.Activity.RESULT_CANCELED);
            throw failure;
        }
    }

    /**
     * Native system UI that covers the app as an activity would (Bluetooth consent, credential
     * confirmation, or the print dialog) and keeps a headless device alive.
     */
    private final class NativeUiActivity {
        final ActivityRecord covered;
        final ProcessRecord coveredProcess;
        final boolean needsPause;

        // Constructed under the activity monitor; only completion releases the reservation.
        NativeUiActivity(ActivityRecord source) {
            ActivityRecord top = source == null ? focusedTaskTopLocked() : topOf(source.taskId);
            covered = top != null && top.app != null ? top : null;
            coveredProcess = covered == null ? null : covered.app;
            needsPause = covered != null && (covered.state == State.RESUMED
                    || covered.state == State.RESUMING || covered.state == State.LAUNCHING);
            if (covered != null) {
                covered.nativeUiCount++;
                covered.resumeAfterNativeUi = true;
            }
            mNativeUiActivities.add(this);
            updateIdle();
        }

        void pauseCovered(boolean userLeaving) {
            final IApplicationThread thread;
            final ClientTransaction transaction;
            synchronized (ActivityTaskManagerService.this) {
                // A detached result callback may already have finished its caller.
                // Admit the pause atomically and retain this process's thread.
                if (!needsPause || !mNativeUiActivities.contains(this) || covered.finishing
                        || !mActivities.contains(covered) || !activityEnabled(covered)
                        || covered.app != coveredProcess || coveredProcess == null
                        || processByPid(coveredProcess.pid) != coveredProcess
                        || coveredProcess.thread == null
                        || (covered.state != State.RESUMED && covered.state != State.RESUMING
                            && covered.state != State.LAUNCHING)) return;
                thread = coveredProcess.thread;
                covered.stopWhenIdle = true;
                setState(covered, State.PAUSING);
                transaction = new ClientTransaction(thread);
                transaction.addTransactionItem(new PauseActivityItem(covered.token, false,
                        userLeaving, false, false));
            }
            try { thread.scheduleTransaction(transaction); }
            catch (RemoteException failure) {
                SystemServer.log("Native consent pause failed: " + failure);
            }
        }

        void awaitPause() {
            if (covered == null) return;
            synchronized (ActivityTaskManagerService.this) {
                long until = SystemClock.uptimeMillis() + 500;
                while (mNativeUiActivities.contains(this) && covered.app == coveredProcess
                        && covered.state == State.PAUSING) {
                    long left = until - SystemClock.uptimeMillis();
                    if (left <= 0) break;
                    try { ActivityTaskManagerService.this.wait(left); }
                    catch (InterruptedException interrupted) {
                        Thread.currentThread().interrupt();
                        return;
                    }
                }
            }
        }

        void finish(Runnable deliver) {
            boolean resumeCovered = false;
            synchronized (ActivityTaskManagerService.this) {
                if (!mNativeUiActivities.remove(this)) return;
                if (covered != null && --covered.nativeUiCount == 0 && covered.resumeAfterNativeUi
                        && covered.state != State.PAUSING) {
                    covered.resumeAfterNativeUi = false;
                    resumeCovered = !covered.finishing && covered.state != State.DESTROYED
                            && mActivities.contains(covered) && activityEnabled(covered)
                            && covered.app == coveredProcess && coveredProcess != null
                            && processByPid(coveredProcess.pid) == coveredProcess
                            && topOf(covered.taskId) == covered && !mHiddenTasks.contains(covered.taskId);
                }
                updateIdle();
                ActivityTaskManagerService.this.notifyAll();
            }
            try { deliver.run(); }
            finally {
                if (resumeCovered) { realStartActivity(covered); resume(covered); }
                updateTopResumed();
            }
        }
    }

    private int requestBluetoothState(Intent intent, String verifiedCaller,
            ProcessRecord callingProcess, boolean internalCreator,
            java.util.function.BooleanSupplier delegated,
            java.util.function.BooleanSupplier publication,
            IBinder resultToToken, String resultWho, int requestCode) {
        // A selector selects the activity; the launched activity receives the outer
        // intent and performs its action (RequestPermissionActivity.parseIntent).
        final String action = intent.getAction();
        final String pkg = verifiedCaller == null ? "android" : verifiedCaller;
        final ApkPackage captured = mPm.get(pkg);
        final BluetoothRequests requests = mBluetoothRequests;
        // Validate before consuming a forwarded result route or scheduling host work.
        requests.validate(action, pkg, captured);
        return requestNativeConsent(intent, callingProcess, internalCreator, delegated, publication,
                resultToToken, resultWho, requestCode, false, (owner, lifetime, beforeWork, completion) ->
                        requests.request(action, pkg, captured, lifetime, beforeWork, completion));
    }

    private int requestDial(Intent intent, String resolvedType, String verifiedCaller,
            ProcessRecord callingProcess, boolean internalCreator,
            java.util.function.BooleanSupplier delegated,
            java.util.function.BooleanSupplier publication,
            IBinder resultToToken, String resultWho, int requestCode) {
        final String pkg = verifiedCaller == null ? "android" : verifiedCaller;
        final ApkPackage captured = mPm.get(pkg);
        if (captured == null && !"android".equals(pkg)) {
            throw new SecurityException("Dial request requires an installed caller");
        }
        final Intent launch = new Intent(intent);
        return requestNativeConsent(launch, callingProcess, internalCreator, delegated, publication,
                resultToToken, resultWho, requestCode, false, (owner, lifetime, beforeWork, completion) -> {
                    java.util.function.BooleanSupplier current = () -> lifetime.getAsBoolean()
                            && (captured == null || mPm.get(pkg) == captured
                                && !mPm.isRemovalPending(pkg) && captured.matchesEnabledApplication(0));
                    mDialRequests.request(launch, pkg, owner == null ? 0 : owner.pid, current,
                            () -> canDelegateExternalUrl(launch, resolvedType), beforeWork,
                            opened -> {
                                SystemServer.log("startActivity: Windows dial request "
                                        + (opened ? "opened" : "canceled or unavailable"));
                                // The confirmation is finished; shell acceptance is not a call result.
                                completion.accept(android.app.Activity.RESULT_CANCELED);
                            });
                });
    }

    private int confirmDeviceCredential(Intent intent, String verifiedCaller,
            ProcessRecord callingProcess, boolean internalCreator,
            java.util.function.BooleanSupplier delegated,
            java.util.function.BooleanSupplier publication,
            IBinder resultToToken, String resultWho, int requestCode) {
        final AuthService auth = mAuth;
        final Intent confirmationIntent = new Intent(intent);
        return requestNativeConsent(intent, callingProcess, internalCreator, delegated, publication,
                resultToToken, resultWho, requestCode, true, (owner, lifetime, beforeWork, completion) -> {
                    if (owner == null || !lifetime.getAsBoolean()) {
                        completion.accept(android.app.Activity.RESULT_CANCELED);
                        return;
                    }
                    final String pkg = owner.packageName != null ? owner.packageName : verifiedCaller;
                    Thread worker = new Thread(() -> {
                        long identity = Binder.clearCallingIdentity();
                        try {
                            beforeWork.run();
                            if (!lifetime.getAsBoolean()) {
                                completion.accept(android.app.Activity.RESULT_CANCELED);
                                return;
                            }
                            final java.util.concurrent.atomic.AtomicBoolean done =
                                    new java.util.concurrent.atomic.AtomicBoolean();
                            AuthService.Confirmation confirmation = ConfirmCredential.request(auth,
                                    confirmationIntent, owner.uid, owner.pid, pkg, result -> {
                                        if (done.compareAndSet(false, true)) completion.accept(result);
                                    });
                            while (confirmation != null && !done.get()) {
                                if (!lifetime.getAsBoolean()) {
                                    confirmation.cancel();
                                    break;
                                }
                                try {
                                    Thread.sleep(250);
                                } catch (InterruptedException interrupted) {
                                    confirmation.cancel();
                                    Thread.currentThread().interrupt();
                                    break;
                                }
                            }
                        } catch (RuntimeException | LinkageError failure) {
                            SystemServer.log("confirm-credential: request failed: " + failure);
                            completion.accept(android.app.Activity.RESULT_CANCELED);
                        } finally {
                            Binder.restoreCallingIdentity(identity);
                        }
                    }, "confirm-credential");
                    worker.setDaemon(true);
                    worker.start();
                });
    }

    @FunctionalInterface
    private interface NativeConsentRequest {
        void enqueue(ProcessRecord owner, java.util.function.BooleanSupplier lifetime,
                Runnable beforeWork, java.util.function.IntConsumer completion);
    }

    private int requestNativeConsent(Intent intent, ProcessRecord callingProcess,
            boolean internalCreator, java.util.function.BooleanSupplier delegated,
            java.util.function.BooleanSupplier publication,
            IBinder resultToToken, String resultWho, int requestCode, boolean callerOwned,
            NativeConsentRequest request) {
        final ActivityRecord source, recipient;
        final ProcessRecord sourceProcess, expectedProcess;
        final String targetWho;
        final int targetCode;
        final boolean forwarded, cancelResult;
        final NativeUiActivity activity;
        synchronized (this) {
            source = resultToToken == null ? null : forToken(resultToToken);
            if (resultToToken != null && (source == null || source.app == null
                    || source.finishing || source.state == State.DESTROYED || !activityEnabled(source)
                    || (internalCreator ? publication == null || !publication.getAsBoolean()
                            : callingProcess == null || source.app != callingProcess))) {
                throw new SecurityException("Native consent result must belong to its live caller activity");
            }
            if (requestCode >= 0 && source == null) {
                throw new SecurityException("Native consent result requires a live activity");
            }
            sourceProcess = source == null ? null : source.app;
            forwarded = source != null && (intent.getFlags() & Intent.FLAG_ACTIVITY_FORWARD_RESULT) != 0;
            if (forwarded && requestCode >= 0) return ActivityManager.START_FORWARD_AND_REQUEST_CONFLICT;
            if (forwarded) {
                ActivityRecord target = source.resultTo;
                recipient = target != null && !isActivityRetired(target) ? target : null;
                targetWho = source.resultWho;
                targetCode = source.requestCode;
                source.resultTo = null;
                if (recipient != null) {
                    recipient.pendingResults.removeIf(result -> {
                        if (!(result instanceof PendingActivityResult pending) || pending.source != source
                                || result.mRequestCode != source.requestCode
                                || !Objects.equals(result.mResultWho, source.resultWho)) return false;
                        recipient.callerState.remove(result.mCallerToken);
                        return true;
                    });
                }
                // A forwarded route belongs to the saved activity, not its old process.
                expectedProcess = null;
            } else {
                recipient = requestCode >= 0 ? source : null;
                targetWho = resultWho;
                targetCode = requestCode;
                expectedProcess = sourceProcess;
            }
            cancelResult = recipient != null && ((intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                    || source.info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE);
            activity = new NativeUiActivity(source);
        }
        // After a result is forwarded/detached (or none was requested), the system UI
        // owns its work. A trampoline may finish or die without canceling that request.
        final boolean detached = forwarded || cancelResult || source == null || requestCode < 0;
        final ProcessRecord consentOwner = sourceProcess != null ? sourceProcess : callingProcess;
        java.util.function.BooleanSupplier lifetime = () -> {
            synchronized (ActivityTaskManagerService.this) {
                return (!callerOwned || (consentOwner != null
                            && !consentOwner.exiting && !consentOwner.dead && !consentOwner.pidSuperseded
                            && processByPid(consentOwner.pid) == consentOwner
                            && (consentOwner.enabledProcessLifetime == null
                                || consentOwner.enabledProcessLifetime.getAsBoolean())
                            && (source == null || source.app == consentOwner && !source.finishing
                                && source.state != State.DESTROYED && mActivities.contains(source)
                                && activityEnabled(source))))
                        && (delegated == null || delegated.getAsBoolean())
                        && (detached || internalCreator || callingProcess == null
                            || !callingProcess.exiting && !callingProcess.dead && !callingProcess.pidSuperseded
                                && processByPid(callingProcess.pid) == callingProcess
                                && (callingProcess.enabledProcessLifetime == null
                                    || callingProcess.enabledProcessLifetime.getAsBoolean()))
                        && (detached
                            || source.app == sourceProcess && !source.finishing
                                && source.state != State.DESTROYED && mActivities.contains(source)
                                && activityEnabled(source) && sourceProcess != null
                                && !sourceProcess.exiting && !sourceProcess.dead
                                && processByPid(sourceProcess.pid) == sourceProcess);
            }
        };
        java.util.function.IntConsumer completion = result -> activity.finish(() -> {
            if (recipient != null && !cancelResult && lifetime.getAsBoolean()) {
                deliverResult(recipient, targetWho, targetCode, result, null, expectedProcess);
            }
        });
        try {
            if (cancelResult) {
                deliverResult(recipient, new ResultInfo(targetWho, targetCode,
                        android.app.Activity.RESULT_CANCELED, null, null), null, null, expectedProcess);
            }
            activity.pauseCovered((intent.getFlags() & Intent.FLAG_ACTIVITY_NO_USER_ACTION) == 0);
            updateTopResumed();
            // A detached request may outlive its source process. Do not attach its
            // later dialog to a recycled PID's window; Gesher owns that dialog.
            ProcessRecord owner = callerOwned ? consentOwner : (detached ? null : sourceProcess);
            request.enqueue(owner, lifetime, activity::awaitPause, completion);
        } catch (SecurityException revoked) {
            // Permission may be revoked after admission consumed a forwarded route.
            // That accepted launch must finish with cancellation, not lose its result.
            completion.accept(android.app.Activity.RESULT_CANCELED);
        } catch (RuntimeException | Error failure) {
            completion.accept(android.app.Activity.RESULT_CANCELED);
            throw failure;
        }
        return ActivityManager.START_SUCCESS;
    }

    private int start(IApplicationThread caller, Intent intent, String resolvedType,
            String callingPackage, IBinder resultToToken, String resultWho, int requestCode,
            ActivityRecord[] started) {
        return start(caller, intent, resolvedType, callingPackage, resultToToken, resultWho,
                requestCode, -1, started);
    }

    /**
     * {@link #start}, into the task {@code launchTaskId} when it has activities
     * (ActivityOptions.setLaunchTaskId: gesher-app's {@code view} puts the activity that
     * receives a URL from Windows, an OAuth redirect, in the app's task).
     */
    private int start(IApplicationThread caller, Intent intent, String resolvedType,
            String callingPackage, IBinder resultToToken, String resultWho, int requestCode,
            int launchTaskId, ActivityRecord[] started) {
        return start(caller, intent, resolvedType, callingPackage, resultToToken, resultWho,
                requestCode, launchTaskId, false, started);
    }

    private int start(IApplicationThread caller, Intent intent, String resolvedType,
            String callingPackage, IBinder resultToToken, String resultWho, int requestCode,
            int launchTaskId, boolean shareIdentity, ActivityRecord[] started) {
        return start(caller, intent, resolvedType, callingPackage, resultToToken, resultWho,
                requestCode, launchTaskId, shareIdentity, started, null);
    }

    private int start(IApplicationThread caller, Intent intent, String resolvedType,
            String callingPackage, IBinder resultToToken, String resultWho, int requestCode,
            int launchTaskId, boolean shareIdentity, ActivityRecord[] started, AppTaskRecord requiredTask) {
        if (requiredTask != null) {
            synchronized (this) {
                if (!hasAppTaskLocked(requiredTask)) {
                    throw new IllegalArgumentException("Unable to find task ID " + launchTaskId);
                }
            }
        }
        try {
            return startSerialized(caller, intent, resolvedType, callingPackage, resultToToken,
                    resultWho, requestCode, launchTaskId, shareIdentity, started, requiredTask);
        } catch (LegacyReviewLaunch review) {
            StackLaunch stack = mStackLaunch.get();
            // A stack defers its remaining suffix as a unit after releasing mLaunchLock.
            if (stack != null && stack.intent == intent) throw review;
            return showLegacyReview(review, review.publish);
        }
    }

    /** Result ownership is detached when the system accepts its review activity. */
    private record ReviewAdmission(ActivityResultRoute route) {}

    /** Only the explicit waiting APIs retain their wait/launch-receipt contract across consent. */
    private int startAwaitingReview(IApplicationThread caller, Intent intent, String resolvedType,
            String callingPackage, IBinder resultToToken, String resultWho, int requestCode,
            int launchTaskId, boolean shareIdentity, ActivityRecord[] started) {
        try {
            return startSerialized(caller, intent, resolvedType, callingPackage, resultToToken,
                    resultWho, requestCode, launchTaskId, shareIdentity, started, null);
        } catch (LegacyReviewLaunch review) {
            int admitted = showLegacyReview(review, review.publish);
            if (!ActivityManager.isStartResultSuccessful(admitted)) return admitted;
            try {
                // No launch/lifecycle monitor is held here. Ordinary startActivity
                // and startActivities never enter this explicitly waiting path.
                return review.completed.get();
            } catch (InterruptedException interrupted) {
                review.abandoned = true;
                Thread.currentThread().interrupt();
                return ActivityManager.START_CANCELED;
            } catch (java.util.concurrent.ExecutionException unavailable) {
                return ActivityManager.START_CANCELED;
            }
        }
    }

    /** Internal continuation only; never crosses Binder or represents caller-provided authority. */
    private static final class LegacyReviewLaunch extends RuntimeException {
        final ApkPackage target;
        final String creator;
        final Intent intent;
        final IBinder sourceToken;
        final String resultWho;
        final int requestCode;
        final ProcessRecord process;
        final boolean internalCreator;
        final java.util.function.BooleanSupplier publication, admit, current;
        final java.util.function.ToIntFunction<ReviewAdmission> publish;
        final Runnable accountCompletion;
        final ProcessRecord senderSource;
        final java.util.concurrent.CompletableFuture<Integer> completed = new java.util.concurrent.CompletableFuture<>();
        volatile boolean abandoned;

        LegacyReviewLaunch(ApkPackage target, String creator, Intent intent, IBinder sourceToken,
                String resultWho, int requestCode, ProcessRecord process, boolean internalCreator,
                java.util.function.BooleanSupplier publication, java.util.function.BooleanSupplier admit,
                java.util.function.BooleanSupplier current,
                java.util.function.ToIntFunction<ReviewAdmission> publish, Runnable accountCompletion,
                ProcessRecord senderSource) {
            super(null, null, false, false);
            this.target = target; this.creator = creator; this.intent = intent;
            this.sourceToken = sourceToken; this.resultWho = resultWho; this.requestCode = requestCode;
            this.process = process; this.internalCreator = internalCreator;
            this.publication = publication; this.admit = admit; this.current = current;
            this.publish = publish; this.accountCompletion = accountCompletion; this.senderSource = senderSource;
        }
    }

    private int showLegacyReview(LegacyReviewLaunch review,
            java.util.function.ToIntFunction<ReviewAdmission> continuation) {
        final NativeUiActivity activity;
        final ReviewAdmission admission;
        synchronized (this) {
            if (!review.admit.getAsBoolean() || mPm.get(review.target.packageName) != review.target
                    || mPm.isRemovalPending(review.target.packageName) || mNativeUiActivities.size() >= 16) {
                return ActivityManager.START_CANCELED;
            }
            ActivityRecord source = review.sourceToken == null ? null : forToken(review.sourceToken);
            if (review.sourceToken != null && (source == null
                    || source.finishing || isActivityRetired(source)
                    || (review.internalCreator
                        ? review.publication != null && !review.publication.getAsBoolean()
                        : source.app == null || source.app != review.process))) {
                throw new SecurityException("Permission review requires its live caller activity");
            }
            boolean forward = source != null
                    && (review.intent.getFlags() & Intent.FLAG_ACTIVITY_FORWARD_RESULT) != 0;
            if (forward && review.requestCode >= 0) return ActivityManager.START_FORWARD_AND_REQUEST_CONFLICT;
            ActivityResultRoute route = forward ? takeForwardResultLocked(source)
                    : new ActivityResultRoute(review.requestCode >= 0 ? source : null,
                            review.resultWho, review.requestCode);
            admission = new ReviewAdmission(route);
            activity = new NativeUiActivity(source);
        }
        try {
            activity.pauseCovered((review.intent.getFlags() & Intent.FLAG_ACTIVITY_NO_USER_ACTION) == 0);
            updateTopResumed();
            mPermissionRequests.reviewPermissions(review.target).whenComplete((confirmed, failure) -> {
                long identity = Binder.clearCallingIdentity();
                Runnable previousCompletion = mAccountCompletion.get();
                ProcessRecord previousSource = mVerifiedIntentSenderSource.get();
                if (review.accountCompletion == null) mAccountCompletion.remove();
                else mAccountCompletion.set(review.accountCompletion);
                if (review.senderSource == null) mVerifiedIntentSenderSource.remove();
                else mVerifiedIntentSenderSource.set(review.senderSource);
                int result = ActivityManager.START_CANCELED;
                try {
                    if (!review.abandoned && failure == null && Boolean.TRUE.equals(confirmed)
                            && review.current.getAsBoolean()
                            && mPm.get(review.target.packageName) == review.target
                            && !mPm.isRemovalPending(review.target.packageName)
                            && !mPm.permissions().isReviewRequired(review.target)) {
                        result = continuation.applyAsInt(admission);
                    }
                } catch (RuntimeException | LinkageError unavailable) {
                    SystemServer.log("permission review launch failed: " + unavailable.getClass().getSimpleName());
                } finally {
                    final boolean accepted = ActivityManager.isStartResultSuccessful(result);
                    try { activity.finish(() -> {
                        if (!accepted) {
                            cancelActivityResult(admission.route);
                            if (review.accountCompletion != null) review.accountCompletion.run();
                        }
                    }); }
                    finally {
                        if (previousCompletion == null) mAccountCompletion.remove();
                        else mAccountCompletion.set(previousCompletion);
                        if (previousSource == null) mVerifiedIntentSenderSource.remove();
                        else mVerifiedIntentSenderSource.set(previousSource);
                        Binder.restoreCallingIdentity(identity);
                        review.completed.complete(result);
                    }
                }
            });
            return ActivityManager.START_SUCCESS;
        } catch (RuntimeException | Error failure) {
            activity.finish(() -> {
                cancelActivityResult(admission.route);
                if (review.accountCompletion != null) review.accountCompletion.run();
            });
            review.completed.complete(ActivityManager.START_CANCELED);
            throw failure;
        }
    }

    private int startSerialized(IApplicationThread caller, Intent intent, String resolvedType,
            String callingPackage, IBinder resultToToken, String resultWho, int requestCode,
            int launchTaskId, boolean shareIdentity, ActivityRecord[] started, AppTaskRecord requiredTask) {
        if (started == null) started = new ActivityRecord[1];
        final int originalPid = Binder.getCallingPid();
        final int originalUid = Binder.getCallingUid();
        final ProcessRecord originalProcess = callerProcess(originalPid);
        final boolean internalCreator = mVerifiedCreator.get() != null;
        final String originalName = internalCreator ? mVerifiedCreator.get() : callingPackage;
        final ApkPackage originalCallerCode = mPm.get(originalName);
        final java.util.function.BooleanSupplier delegated = mVerifiedLifetime.get();
        final java.util.function.BooleanSupplier publication = mVerifiedPublication.get();
        if (publication != null && !publication.getAsBoolean()) return ActivityManager.START_CANCELED;
        // The legacy self-launcher attaches its real app thread before its
        // first package has been assigned. Enroll that exact process once, through
        // a launcher request for its own installed UID, not a claimed host identity.
        final boolean legacyBootstrap = !internalCreator && originalCallerCode != null
                && originalCallerCode.uid() == originalUid
                && intent != null && Intent.ACTION_MAIN.equals(intent.getAction())
                && intent.hasCategory(Intent.CATEGORY_LAUNCHER)
                && (intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                && resultToToken == null && resultWho == null && requestCode <= 0 && launchTaskId < 0
                && legacyBootstrapProcess(originalProcess, caller, originalPid, originalUid);
        String verifiedCaller = mVerifiedCreator.get();
        if (verifiedCaller == null && mAm != null && !mAm.callers().isSystem()) {
            if (legacyBootstrap) {
                verifiedCaller = originalCallerCode.packageName;
            } else {
                verifiedCaller = mAm.callers().requirePackage(callingPackage);
                boolean matchingThread = false;
                synchronized (this) {
                    for (ProcessRecord app : mProcesses) {
                        if (app.pid == originalPid && !app.exiting
                                && verifiedCaller.equals(app.packageName) && caller != null
                                && app.thread.asBinder().equals(caller.asBinder())) {
                            matchingThread = true;
                            break;
                        }
                    }
                }
                if (!matchingThread) throw new SecurityException("Unrecognized activity caller thread");
            }
        }
        if (PackageInstallerService.isConfirmationIntent(intent)) {
            boolean systemCreator = internalCreator && "android".equals(originalName)
                    && originalCallerCode == null;
            if (internalCreator && (delegated == null || !delegated.getAsBoolean()
                    || originalCallerCode == null && !systemCreator)) {
                return ActivityManager.START_CANCELED;
            }
            ProcessRecord source = internalCreator ? mVerifiedIntentSenderSource.get() : originalProcess;
            boolean newTask = (intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0;
            var visit = new InstallConfirmationVisit(resultToToken, source, resultWho, requestCode);
            return mPm.packageInstallerService().openConfirmation(intent, visit, newTask,
                    internalCreator ? originalCallerCode : null, systemCreator);
        }
        if (intent != null && PackageManager.ACTION_REQUEST_PERMISSIONS.equals(intent.getAction())) {
            return requestPermissions(caller, callingPackage, intent, resultToToken,
                    resultWho, requestCode);
        }
        if ((ExactAlarmAccessRequests.handles(intent, resolvedType) || DeviceAdminRequests.handles(intent, resolvedType))
                && mPm.get(ExactAlarmAccessRequests.PACKAGE) == null) {
            ResolveInfo settings = mPm.resolveIntent(intent, resolvedType, PackageManager.MATCH_DEFAULT_ONLY, 0);
            if (settings != null && (ExactAlarmAccessRequests.isActivity(settings.activityInfo)
                    || DeviceAdminRequests.isActivity(settings.activityInfo))) {
                return requestExactAlarmAccess(intent, callingPackage, resultToToken, resultWho,
                        requestCode, launchTaskId, requiredTask);
            }
        }
        if (AccountChooser.handles(intent)) {
            return chooseAccount(caller, callingPackage, intent, resultToToken, resultWho, requestCode);
        }
        if (AppLinkDomains.resolvesAsAppLink(intent) && appLinkChoices(intent, resolvedType) > 1) {
            // Several approved apps, or several browsers and no default one: the user
            // chooses, as Android's resolver asks; iteration order never decides.
            Intent chooser = Intent.createChooser(intent, null)
                    .addFlags(intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK);
            return chooseIntent(chooser, verifiedCaller, originalProcess, internalCreator,
                    delegated, publication, resultToToken, resultWho, requestCode,
                    launchTaskId, shareIdentity, started, requiredTask);
        }
        if (IntentChooser.handles(intent)) {
            return chooseIntent(intent, verifiedCaller, originalProcess, internalCreator,
                    delegated, publication, resultToToken, resultWho, requestCode,
                    launchTaskId, shareIdentity, started, requiredTask);
        }
        // Starts from apps resolve implicit intents to filters with CATEGORY_DEFAULT, as
        // ActivityStarter asks (MATCH_DEFAULT_ONLY); gesher-app's launcher (no caller)
        // resolves MAIN/LAUNCHER in a package, as a launcher does.
        ActivityInfo info;
        ApkPackage targetCode;
        synchronized (mPm) {
            info = resolve(intent, resolvedType, caller != null && !legacyBootstrap);
            targetCode = info == null ? null : mPm.get(info.packageName);
        }
        if (legacyBootstrap && (info == null || targetCode != originalCallerCode
                || !originalCallerCode.packageName.equals(info.packageName))) {
            // An unenrolled process cannot reach external-handler or another
            // package's paths by pretending those are its own initial launch.
            throw new SecurityException("Initial launch does not match the attached process package");
        }
        if (info != null && PackageInstallerService.INSTALL_START.getPackageName().equals(info.packageName)
                && PackageInstallerService.INSTALL_START.getClassName().equals(info.name)) {
            return startInstallRequest(caller, intent, resolvedType, callingPackage, verifiedCaller,
                    internalCreator, originalCallerCode, delegated, originalProcess, originalPid,
                    originalUid, resultToToken, resultWho, requestCode);
        }
        if (info == null) {
            boolean bluetoothRequest = BluetoothRequests.handles(intent, resolvedType);
            boolean dialRequest = DialRequests.handles(intent) && canDelegateExternalUrl(intent, resolvedType);
            if (requiredTask == null && (bluetoothRequest || dialRequest)) {
                // Standalone services share the APK's PID and UID. Local Binder calls
                // are normally trusted control-plane work, but must not turn that
                // admitted APK (or a retired admission) into the Android system caller.
                // A verified PendingIntent creator already carries its own authority.
                if (!internalCreator && originalPid == android.os.Process.myPid()
                        && originalUid >= android.os.Process.FIRST_APPLICATION_UID) {
                    verifiedCaller = inProcessCaller(caller, callingPackage, originalProcess,
                            originalPid, originalUid).packageName;
                }
                return bluetoothRequest
                        ? requestBluetoothState(intent, verifiedCaller, originalProcess,
                                internalCreator, delegated, publication, resultToToken, resultWho, requestCode)
                        : requestDial(intent, resolvedType, verifiedCaller, originalProcess,
                                internalCreator, delegated, publication, resultToToken, resultWho, requestCode);
            }
            if (requiredTask == null && mAuth != null
                    && ConfirmCredential.handles(intent, resolvedType)) {
                // Settings' ConfirmDeviceCredentialActivity on Android; here Windows Hello's
                // prompt over the caller. A caller without a live app process has no
                // window to own the prompt: its request ends as canceled.
                return confirmDeviceCredential(intent, verifiedCaller, originalProcess,
                        internalCreator, delegated, publication, resultToToken, resultWho, requestCode);
            }
            if (requiredTask == null && PrintManagerService.handles(intent)) {
                return startPrintDialog(verifiedCaller, intent, resultToToken);
            }
            if (DocumentPicker.handles(intent)) {
                return startDocumentPicker(caller, originalName, intent, resolvedType,
                        resultToToken, resultWho, requestCode, launchTaskId, requiredTask);
            }
            if (requiredTask != null) return ActivityManager.START_INTENT_NOT_RESOLVED;
            if (intent != null) {
                String action = intent.getAction();
                // RoleManager.createRequestRoleIntent's REQUEST_ROLE, with no installed
                // activity for it. RoleManager reports no role available (app/README.md),
                // and Android's role controller answers a request for an unavailable role
                // by finishing RequestRoleActivity with no UI and no result: the requester
                // gets RESULT_CANCELED. Apps that skip isRoleAvailable() (Me, #662) would
                // otherwise crash with ActivityNotFoundException. No role is granted.
                if ("android.app.role.action.REQUEST_ROLE".equals(action)
                        && intent.getComponent() == null && intent.getPackage() == null) {
                    // A PendingIntent started for a result answers its sender's activity.
                    ProcessRecord expected = internalCreator
                            ? mVerifiedIntentSenderSource.get() : originalProcess;
                    ActivityRecord source = resultToToken != null && requestCode >= 0
                            ? forToken(resultToToken) : null;
                    ProcessRecord sourceProcess;
                    synchronized (this) {
                        // source.app changes while a process attaches or dies.
                        sourceProcess = source == null ? null : source.app;
                    }
                    boolean answered = sourceProcess != null && sourceProcess == expected
                            && (internalCreator || sourceProcess.pid == originalPid);
                    if (answered) {
                        // deliverResult rechecks the process under its own lock.
                        deliverResult(source, resultWho, requestCode,
                                android.app.Activity.RESULT_CANCELED, null, sourceProcess);
                    }
                    SystemServer.log("startActivity: " + action + ": no role is available"
                            + (answered ? "; RESULT_CANCELED to the requesting activity"
                                    : resultToToken == null || requestCode < 0
                                            ? "; no result requested"
                                            : "; no result: the requester is not the caller's live activity"));
                    return ActivityManager.START_SUCCESS;
                }
                // Apps such as Gmail open a channel's settings without first resolving
                // the intent. With no Settings APK, START_INTENT_NOT_RESOLVED becomes
                // an uncaught ActivityNotFoundException on their UI thread. Windows
                // manages Gesher's app toasts, so open its notification controls. Use
                // a fixed URI: package/channel extras are not shell input. Individual
                // Android channel controls are not provided by this Windows page.
                if (intent.getComponent() == null
                        && (intent.getPackage() == null
                            || "com.android.settings".equals(intent.getPackage()))
                        && ("android.settings.APP_NOTIFICATION_SETTINGS".equals(action)
                            || "android.settings.CHANNEL_NOTIFICATION_SETTINGS".equals(action))) {
                    boolean opened = sOpenNotificationSettings.test("ms-settings:notifications");
                    SystemServer.log("startActivity: " + action
                            + ": Windows notification settings " + (opened ? "opened" : "unavailable"));
                    return opened ? ActivityManager.START_SUCCESS
                            : ActivityManager.START_INTENT_NOT_RESOLVED;
                }
                // Other Settings screens (SettingsIntents): an app's details in Gesher's
                // Control Center, a device page in Windows Settings. Without this every
                // "App info" was ActivityNotFoundException ("Application not found").
                SettingsIntents.Target settings;
                synchronized (mPm) {
                    settings = SettingsIntents.resolve(intent, pkg -> mPm.get(pkg) != null);
                }
                if (settings != null && settings.controlCenter && settings.packageName != null
                        && android.provider.Settings.ACTION_APPLICATION_DETAILS_SETTINGS.equals(action)
                        && !internalCreator && resultToToken != null) {
                    // An app's own App info while one of its background permissions awaits
                    // the user's choice (microG asks this way): on Android that page offers
                    // the choice; here the background dialog does, and the result follows it.
                    final ActivityRecord source = forToken(resultToToken);
                    final ProcessRecord process;
                    final boolean callerOwnsSource;
                    synchronized (this) {
                        // source.app and its thread change while a process attaches or dies.
                        process = source == null ? null : source.app;
                        IApplicationThread thread = process == null ? null : process.thread;
                        callerOwnsSource = thread != null && caller != null && process.pid == originalPid
                                && caller.asBinder().equals(thread.asBinder());
                    }
                    final ApkPackage captured = mPm.get(settings.packageName);
                    if (callerOwnsSource && settings.packageName.equals(source.info.packageName)
                            && captured != null && captured.uid() == originalUid
                            && mPermissionRequests.backgroundSettings(captured, () -> {
                                synchronized (ActivityTaskManagerService.this) {
                                    if (requestCode < 0 || source.app != process || source.finishing
                                            || source.state == State.DESTROYED || !mActivities.contains(source)
                                            || mPm.get(settings.packageName) != captured) return;
                                }
                                // deliverResult rechecks the process under its own lock.
                                deliverResult(source, resultWho, requestCode,
                                        android.app.Activity.RESULT_CANCELED, null, process);
                            })) {
                        SystemServer.log("startActivity: " + action + ": background permission choice for "
                                + settings.packageName);
                        return ActivityManager.START_SUCCESS;
                    }
                }
                if (settings != null) {
                    // Settings answers a startActivityForResult when the user leaves it.
                    // Only to an activity of the calling process: another app's token
                    // must not receive a result it did not ask for.
                    ActivityRecord source = resultToToken != null ? forToken(resultToToken) : null;
                    ProcessRecord sourceProcess = source != null ? source.app : null;
                    boolean ownActivity = sourceProcess != null && sourceProcess == originalProcess
                            && sourceProcess.pid == originalPid;
                    boolean wantsResult = ownActivity && requestCode >= 0;
                    // Wait for the details to close, even when the app only requested a
                    // lifecycle transition. Windows' external Settings pages and the
                    // Control Center's main view do not report completion.
                    SettingsResults.Pending pending = ownActivity && settings.controlCenter
                            && settings.packageName != null
                            ? new SettingsResults.Pending(source, sourceProcess, resultWho,
                                    requestCode, action, settings.packageName)
                            : null;
                    String token = pending == null ? null : settingsResults().register(pending);
                    if (pending != null && token == null) return ActivityManager.START_CANCELED;
                    // The opener can cancel admission before the host shows the visit.
                    // Normal queue publication never replaces another package's request.
                    java.util.function.Consumer<String> replaced = old -> {
                        SettingsResults results = mSettingsResults;
                        if (results != null) results.cancel(old);
                    };
                    boolean opened = settings.controlCenter
                            ? ControlCenter.open(settings.packageName, token, replaced)
                            : sOpenSettingsPage.test(settings.windowsUri);
                    SystemServer.log("startActivity: " + action + ": " + settings
                            + (opened ? " opened" : " unavailable")
                            + (token != null ? " (waiting for details to close)" : ""));
                    if (!opened) {
                        if (token != null) settingsResults().discard(token);
                        return ActivityManager.START_INTENT_NOT_RESOLVED;
                    }
                    if (pending != null) {
                        pending.releaseCover = coverWithSettings(source, sourceProcess, intent);
                    } else if (wantsResult) {
                        deliverResult(source, resultWho, requestCode,
                                android.app.Activity.RESULT_CANCELED, null);
                    }
                    return ActivityManager.START_SUCCESS;
                }
                if (Intent.ACTION_VIEW.equals(action)
                        || WindowsUriHandlers.handlesScheme(intent.getScheme())) {
                    Uri data = intent.getData();
                    if (data != null) {
                        String scheme = data.getScheme();
                        if (Intent.ACTION_VIEW.equals(action) && ("http".equalsIgnoreCase(scheme)
                                || "https".equalsIgnoreCase(scheme))
                                || WindowsUriHandlers.handlesScheme(scheme)) {
                            // Also a VIEW for the Windows default browser's package
                            // (BrowserPackageSupport), or a mailto/tel/sms/geo request for
                            // Windows' handler (WindowsUriHandlers): resolve() runs neither.
                            final ActivityRecord resultSource;
                            final ProcessRecord expectedResultProcess;
                            final String resultTargetWho;
                            final int resultTargetCode;
                            synchronized (this) {
                                ActivityRecord source = forToken(resultToToken);
                                // IntentSender already authenticated its holder before clearing
                                // Binder identity. The creator is not the result recipient.
                                boolean authenticated = internalCreator
                                        ? publication != null && publication.getAsBoolean()
                                        : originalProcess != null && source != null
                                            && source.app == originalProcess;
                                if (authenticated && source != null
                                        && (intent.getFlags() & Intent.FLAG_ACTIVITY_FORWARD_RESULT) != 0) {
                                    if (requestCode >= 0) {
                                        return ActivityManager.START_FORWARD_AND_REQUEST_CONFLICT;
                                    }
                                    // The trusted source owns this route even when its
                                    // recipient belongs to another application process.
                                    ActivityRecord recipient = source.resultTo;
                                    resultSource = recipient != null && !isActivityRetired(recipient)
                                            ? recipient : null;
                                    resultTargetWho = source.resultWho;
                                    resultTargetCode = source.requestCode;
                                    source.resultTo = null;
                                    if (resultSource != null) {
                                        // A finishing trampoline may already have queued a
                                        // result. Remove only its result, not another child's
                                        // result that happens to use the same request code.
                                        resultSource.pendingResults.removeIf(result -> {
                                            if (!(result instanceof PendingActivityResult pending)
                                                    || pending.source != source
                                                    || result.mRequestCode != source.requestCode
                                                    || !java.util.Objects.equals(result.mResultWho,
                                                            source.resultWho)) return false;
                                            resultSource.callerState.remove(result.mCallerToken);
                                            return true;
                                        });
                                    }
                                    // A forwarded result belongs to the original activity
                                    // record, whose saved state can outlive its process.
                                    // Its current record/code lifetime is checked at delivery.
                                    expectedResultProcess = null;
                                } else {
                                    resultSource = authenticated && requestCode >= 0 ? source : null;
                                    resultTargetWho = resultWho;
                                    resultTargetCode = requestCode;
                                    expectedResultProcess = resultSource == null ? null : resultSource.app;
                                }
                            }
                            boolean externalTarget = canDelegateExternalUrl(intent, resolvedType);
                            // The handler receives the URI with the fields of the intent's
                            // contract (WindowsUriHandlers.windowsUri); a browser the URL.
                            String externalUri = WindowsUriHandlers.handlesScheme(scheme)
                                    ? WindowsUriHandlers.windowsUri(intent) : data.toString();
                            boolean opened = externalTarget && externalUri != null
                                    && sOpenExternalUrl.test(externalUri);
                            SystemServer.log("startActivity: Windows external URL "
                                    + (opened ? "opened" : "unavailable") + " (" + scheme + ")");
                            // ActivityStarter cancels a failed launch or detaches an explicit
                            // NEW_TASK result. Shell acceptance alone does not mean an ordinary
                            // result-producing activity finished; do not fabricate that completion.
                            boolean cancelResult = !opened
                                    || (intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0;
                            if (cancelResult && resultSource != null) {
                                deliverResult(resultSource, new ResultInfo(resultTargetWho, resultTargetCode,
                                        android.app.Activity.RESULT_CANCELED, null, null), null, null,
                                        expectedResultProcess);
                            }
                            return opened ? ActivityManager.START_SUCCESS
                                    : !externalTarget && resolutionIntent(intent).getComponent() != null
                                            ? ActivityManager.START_CLASS_NOT_FOUND
                                    : ActivityManager.START_INTENT_NOT_RESOLVED;
                        }
                    }
                }
            }
            SystemServer.log("startActivity: nothing handles " + intent);
            return ActivityManager.START_INTENT_NOT_RESOLVED;
        }
        int componentCallerUid = verifiedCaller == null ? android.os.Process.SYSTEM_UID
                : mPm.getPackageUid(verifiedCaller, 0, 0);
        if (info.applicationInfo == null || mPm.permissions().checkComponentPermission(info.permission,
                componentCallerUid, info.applicationInfo.uid, info.exported) != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException(info.exported ? "Activity permission denied" : "Activity is not exported");
        }
        final String admittedCaller = verifiedCaller;
        final ActivityRecord[] result = started;
        final Runnable accountCompletion = mAccountCompletion.get();
        boolean needsReview = targetCode != null && mPm.permissions().isReviewRequired(targetCode);
        StackLaunch stack = mStackLaunch.get();
        // Binder normally supplies a parcel copy, but standalone callers share this
        // VM. A deferred request must not retain their mutable Intent. Batch members
        // already have private snapshots and keep their exact publication marker.
        final Intent admittedIntent = needsReview && (stack == null || stack.intent != intent)
                ? new Intent(intent) : intent;
        java.util.function.ToIntFunction<ReviewAdmission> publish = admission -> publishActivityStart(caller, admittedIntent,
                callingPackage, resultToToken, resultWho, requestCode, launchTaskId, shareIdentity,
                result, requiredTask, originalPid, originalUid, originalProcess, internalCreator,
                originalCallerCode, delegated, publication, legacyBootstrap, admittedCaller,
                info, targetCode, accountCompletion, admission);
        if (needsReview) {
            java.util.function.BooleanSupplier current = () ->
                    (admittedCaller == null || internalCreator && "android".equals(admittedCaller)
                        && originalCallerCode == null || originalCallerCode != null
                        && mPm.get(admittedCaller) == originalCallerCode
                        && !mPm.isRemovalPending(admittedCaller)
                        && originalCallerCode.matchesEnabledApplication(0))
                    && (delegated == null || delegated.getAsBoolean())
                    && (!legacyBootstrap
                        || legacyBootstrapProcess(originalProcess, caller, originalPid, originalUid));
            java.util.function.BooleanSupplier admit = () -> current.getAsBoolean()
                    && (publication == null || publication.getAsBoolean())
                    && (internalCreator || admittedCaller == null || originalProcess != null
                        && callerProcess(originalPid) == originalProcess && !originalProcess.exiting);
            throw new LegacyReviewLaunch(targetCode, admittedCaller == null ? "android" : admittedCaller,
                    admittedIntent, resultToToken, resultWho, requestCode, originalProcess, internalCreator,
                    publication, admit, current, publish, accountCompletion, mVerifiedIntentSenderSource.get());
        }
        return publish.applyAsInt(null);
    }

    /** Publish an already authenticated launch after any host consent, retaining its exact origins. */
    private int publishActivityStart(IApplicationThread caller, Intent intent, String callingPackage,
            IBinder resultToToken, String resultWho, int requestCode, int launchTaskId,
            boolean shareIdentity, ActivityRecord[] started, AppTaskRecord requiredTask,
            int originalPid, int originalUid, ProcessRecord originalProcess, boolean internalCreator,
            ApkPackage originalCallerCode, java.util.function.BooleanSupplier delegated,
            java.util.function.BooleanSupplier publication, boolean legacyBootstrap, String verifiedCaller,
            ActivityInfo info, ApkPackage targetCode, Runnable accountCompletion, ReviewAdmission review) {
        synchronized (mLaunchLock) {
        final String attributedCaller = verifiedCaller;
        final boolean systemCreator = internalCreator && "android".equals(attributedCaller)
                && originalCallerCode == null;
        final java.util.function.BooleanSupplier sourceLifetime = () ->
                (attributedCaller == null || systemCreator || originalCallerCode != null
                    && mPm.get(attributedCaller) == originalCallerCode && !mPm.isRemovalPending(attributedCaller)
                    && originalCallerCode.matchesEnabledApplication(0))
                && (delegated == null || delegated.getAsBoolean());
        // A normal app must still be the authenticated process when its request is
        // accepted. Once accepted, its exit does not cancel a queued target launch;
        // the retained lifetime is the package/delegated capability generation.
        final java.util.function.BooleanSupplier sourceCurrent = () ->
                sourceLifetime.getAsBoolean()
                && (review != null || attributedCaller == null || internalCreator || originalProcess != null
                    && callerProcess(originalPid) == originalProcess && !originalProcess.exiting)
                && (!legacyBootstrap
                    || legacyBootstrapProcess(originalProcess, caller, originalPid, originalUid))
                && (review != null || publication == null || publication.getAsBoolean());
        Intent launch = new Intent(intent);
        launch.setComponent(new ComponentName(info.packageName, info.name));
        final ActivityCallerState.Origin callerOrigin;
        final ActivityCallerState.Snapshot callerSnapshot;
        synchronized (mPm) {
            if (!sourceCurrent.getAsBoolean()) return ActivityManager.START_CANCELED;
            if (mAm == null) throw new IllegalStateException("Activity caller permission service unavailable");
            callerOrigin = attributedCaller == null || systemCreator
                    ? new ActivityCallerState.Origin(null, systemCreator ? android.os.Process.SYSTEM_UID
                            : originalUid, systemCreator ? "android" : null, true, shareIdentity)
                    : new ActivityCallerState.Origin(originalCallerCode, originalCallerCode.uid(),
                            attributedCaller, false, shareIdentity);
            callerSnapshot = ActivityCallerState.capture(callerOrigin, launch, mAm.uriGrants());
            // ActivityStarter.Request.resolveActivity: the target's declared caller access to
            // the Intent's content URIs is checked with its URI grants, before any state changes.
            mAm.uriGrants().enforceRequiredContentUriPermission(callerOrigin.system ? null : callerOrigin.code,
                    info.requireContentUriPermissionFromCaller, launch);
        }
        final List<UriGrants.Grant> preparedGrants = mAm.uriGrants().prepareIntent(
                callerOrigin.uid, info.packageName, launch);
        int callingPid = originalPid;
        ActivityRecord source;
        synchronized (this) {
            source = resultToToken != null ? forToken(resultToToken) : null;
            // A forwarding trampoline commonly finishes as soon as its start is
            // accepted. Its detached result route still owns the original task;
            // losing that token must not force NEW_TASK and cancel the real owner.
            if (review != null && (source == null || source.finishing || isActivityRetired(source))
                    && review.route.recipient != null && !review.route.recipient.finishing
                    && !isActivityRetired(review.route.recipient)) {
                source = review.route.recipient;
            }
        }
        ActivityRecord resultRecipient = review == null ? source : review.route.recipient;
        String effectiveResultWho = review == null ? resultWho : review.route.who;
        int effectiveRequestCode = review == null ? requestCode : review.route.requestCode;
        StackLaunch stack = mStackLaunch.get();
        boolean publishHistory = stack != null && stack.intent == intent;
        boolean inAppTask = requiredTask != null;
        // Single launches and batches share Android's task/manifest semantics;
        // only a batch defers the creation of its activity history.
        int launchFlags = taskLaunchFlags(info, intent, source, inAppTask,
                effectiveRequestCode >= 0 && resultRecipient != null);
        launch.setFlags(launchFlags);
        // Whether it leaves the activity below it visible (its theme), read before the lock.
        boolean translucent = ActivityTheme.isTranslucentOrFloating(info);
        ActivityRecord r = null;
        ActivityRecord deliverTo = null;
        ActivityRecord reusedTaskTop = null;
        ActivityRecord resetTaskRoot = null;
        List<ActivityRecord> clearTop = new ArrayList<>();
        ActivityRecord pause = null;
        ProcessRecord bind = null;
        boolean launchNow = false;
        boolean needProcess = false;
        boolean cancelResult = false;
        ProcessRecord resultProcess = null;
        String sourceWindowMode = null;
        List<ActivityRecord> reconfigure = new ArrayList<>();
        Runnable beforePublication = mBeforeActivityPublication;
        if (beforePublication != null) beforePublication.run();
        // The intent's URI grants are published before this monitor (lock order: mPm, then
        // this) under their own owner; the record that receives the intent keeps the owner,
        // and a start that delivers it to no record revokes it.
        final StartGrants startGrants = publishStartGrants(preparedGrants);
        boolean startGrantsKept = false;
        try {
            synchronized (this) {
                if (requiredTask != null && !hasAppTaskLocked(requiredTask)) {
                    return ActivityManager.START_CANCELED;
                }
                if (targetCode == null || mPm.get(info.packageName) != targetCode
                        || mPm.isRemovalPending(info.packageName) || !sourceCurrent.getAsBoolean()
                        || mPm.permissions().isReviewRequired(targetCode)
                        || !targetCode.componentEnabled(info.name, ApkPackage.ComponentKind.ACTIVITY)
                        || info.applicationInfo == null || !java.util.Objects.equals(info.applicationInfo.sourceDir, targetCode.apkPath)) {
                    return ActivityManager.START_CANCELED;
                }
                if (mPm.permissions().checkComponentPermission(info.permission, callerOrigin.uid,
                        info.applicationInfo.uid, info.exported) != PackageManager.PERMISSION_GRANTED) {
                    return ActivityManager.START_CANCELED;
                }
                if (review == null && attributedCaller != null && !internalCreator && (originalProcess == null
                        || callerProcess(originalPid) != originalProcess || originalProcess.exiting)) {
                    throw new SecurityException("Activity caller retired before publication");
                }
                // ActivityStarter.computeLaunchingTaskFlags rejects singleTask and
                // singleInstance in a nonempty explicit task, including a matching root.
                if (inAppTask && (info.launchMode == ActivityInfo.LAUNCH_SINGLE_TASK
                        || info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE)) {
                    throw new IllegalArgumentException("Cannot launch singleTask/singleInstance into nonempty task "
                            + requiredTask.id);
                }
                if (legacyBootstrap && (processFor(info.packageName,
                        componentProcess(info.packageName, info.processName)) != null
                        || starting(info.packageName, componentProcess(info.packageName, info.processName)))) {
                    return ActivityManager.START_CANCELED;
                }
                // startActivityIntentSender authenticated this result activity before
                // clearing Binder identity. Creator authority still controls the target;
                // window visibility follows the live recipient that requested its UI.
                boolean delegatedResult = internalCreator && source != null && source.app != null;
                sourceWindowMode = publishHistory && source != null && source.batchOwner == stack.owner
                        ? source.inheritedWindowMode : sourceWindowMode(delegatedResult ? source.app.thread : caller,
                        delegatedResult ? source.info.packageName : callingPackage, source,
                        delegatedResult ? source.app.pid : callingPid,
                        resultToToken == null, info.packageName,
                        componentProcess(info.packageName, info.processName));
                int taskId = findLaunchTaskId(info, launch, source, launchTaskId);
                ActivityRecord top = topOf(taskId);
                // A result-bearing singleInstance launch stays with its caller.
                // Retire the previous instance in another task before launching
                // this one, retaining the new result route and global uniqueness.
                if (info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE
                        && source != null && taskId == source.taskId) {
                    for (ActivityRecord activity : mActivities) {
                        if (activity.taskId != taskId && !activity.finishing
                                && activity.component().equals(launch.getComponent())) clearTop.add(activity);
                    }
                }
                boolean clearTask = (launchFlags & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                        && (launchFlags & Intent.FLAG_ACTIVITY_CLEAR_TASK) != 0;
                if (clearTask) {
                    for (int i = mActivities.size() - 1; i >= 0; i--) {
                        ActivityRecord activity = mActivities.get(i);
                        if (activity.taskId == taskId && !activity.finishing) clearTop.add(activity);
                    }
                    top = null;
                }
                boolean documentIntoExisting = (launchFlags & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0
                        && (launchFlags & Intent.FLAG_ACTIVITY_MULTIPLE_TASK) == 0;
                boolean singleTop = accountCompletion == null
                        && (info.launchMode == ActivityInfo.LAUNCH_SINGLE_TOP
                        || info.launchMode == ActivityInfo.LAUNCH_SINGLE_TASK
                        || info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE
                        || info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE_PER_TASK
                        || documentIntoExisting
                        || (launchFlags & Intent.FLAG_ACTIVITY_SINGLE_TOP) != 0);
                boolean clearToInstance = (launchFlags & Intent.FLAG_ACTIVITY_CLEAR_TOP) != 0
                        || documentIntoExisting
                        || accountCompletion == null && (info.launchMode == ActivityInfo.LAUNCH_SINGLE_TASK
                                || info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE
                                || info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE_PER_TASK);
                ActivityRecord below = !clearTask && clearToInstance
                        ? belowInTask(taskId, launch.getComponent()) : null;
                ActivityRecord reordered = accountCompletion == null && (!inAppTask
                        || (launchFlags & Intent.FLAG_ACTIVITY_NEW_TASK) != 0) && !clearTask && !clearToInstance
                        && (launchFlags & Intent.FLAG_ACTIVITY_REORDER_TO_FRONT) != 0
                        ? belowInTask(taskId, launch.getComponent()) : null;
                ActivityRecord taskRoot = rootOf(taskId);
                if (inAppTask && top != null && !clearTask && !clearToInstance
                        && (launchFlags & Intent.FLAG_ACTIVITY_REORDER_TO_FRONT) == 0
                        && (launchFlags & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                        && requiredTask.baseComponent.equals(launch.getComponent())) {
                    // ActivityStarter.complyActivityFlags uses the explicit task's
                    // original component here, not Intent.filterEquals or its current
                    // bottom activity. Clear/document/reorder flags take precedence.
                    reusedTaskTop = top;
                } else if (top != null && activityCodeCurrent(top) && top.component().equals(launch.getComponent())
                        && singleTop) {
                    startGrantsKept = keepStartGrantsLocked(top, startGrants);
                    deliverTo = top;
                } else if (below != null && singleTop) {
                    // Task.performClearTop retains a singleTop/singleTask/document
                    // destination, including one whose client has not been created.
                    startGrantsKept = keepStartGrantsLocked(below, startGrants);
                    deliverTo = below;
                    for (int i = mActivities.size() - 1; i >= 0; i--) {
                        ActivityRecord a = mActivities.get(i);
                        if (a == below) break;
                        if (a.taskId == taskId && !a.finishing && a.state != State.DESTROYED) {
                            clearTop.add(a);
                        }
                    }
                } else if (reordered != null) {
                    startGrantsKept = keepStartGrantsLocked(reordered, startGrants);
                    mActivities.remove(reordered);
                    mActivities.add(reordered);
                    deliverTo = reordered;
                } else if (!inAppTask && accountCompletion == null
                        && top != null && !clearTask && !clearToInstance
                        && (launchFlags & Intent.FLAG_ACTIVITY_REORDER_TO_FRONT) == 0
                        && (launchFlags & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                        && launchTaskId < 0 && taskRoot != null
                        && taskRoot.intent.filterEquals(launch)) {
                    // ActivityStarter.complyActivityFlags: a matching NEW_TASK root
                    // brings its existing task forward; it does not duplicate the root.
                    reusedTaskTop = top;
                    if ((launchFlags & Intent.FLAG_ACTIVITY_RESET_TASK_IF_NEEDED) != 0) {
                        resetTaskRoot = taskRoot;
                        collectTaskLaunchFinishesLocked(taskRoot,
                                (info.flags & ActivityInfo.FLAG_CLEAR_TASK_ON_LAUNCH) != 0, clearTop);
                    }
                } else {
                    if (below != null) {
                        // Standard-mode CLEAR_TOP recreates the matching instance as
                        // well as removing the records above it.
                        for (int i = mActivities.size() - 1; i >= 0; i--) {
                            ActivityRecord activity = mActivities.get(i);
                            if (activity.taskId == taskId && !activity.finishing) clearTop.add(activity);
                            if (activity == below) break;
                        }
                    }
                    ActivityRecord resultRecord = effectiveRequestCode >= 0
                            && (launchFlags & Intent.FLAG_ACTIVITY_NEW_TASK) == 0 ? resultRecipient : null;
                    r = new ActivityRecord(info, launch, taskId, callingPid, callingPackage,
                            resultRecord, effectiveResultWho, effectiveRequestCode, targetCode);
                    startGrantsKept = keepStartGrantsLocked(r, startGrants);
                    r.callerState.add(r.initialCallerInfoAccessToken, callerSnapshot);
                    r.sourceLifetime = sourceLifetime;
                    r.accountCompletion = accountCompletion;
                    r.inheritedWindowMode = sourceWindowMode;
                    r.translucent = translucent;
                    r.batchOwner = publishHistory ? stack.owner : null;
                    r.deferredHistory = publishHistory;
                    r.historyEntry = publishHistory;
                    // A start in a task moved to the back brings it to the front.
                    mHiddenTasks.remove(taskId);
                    // The activity in front in its task is paused first; other tasks' stay
                    // resumed (multi-resume: each visible task's top activity is resumed).
                    ActivityRecord front = publishHistory ? null : front(r);
                    mActivities.add(r);
                    // Replacing the activities of an explicit AppTask must not
                    // transfer its retained owner/capability to the new target.
                    recordAppTaskLocked(r, clearTask && !inAppTask);
                    updateIdle();
                    focusTaskLocked(taskId);
                    // Its orientation may turn the task's display (windows3 track).
                    if (!publishHistory && updateRotationLocked(taskId)) {
                        for (ActivityRecord a : mActivities) {
                            if (a != r && a.taskId == taskId && !a.finishing && a.app != null) {
                                reconfigure.add(a);
                            }
                        }
                    }
                    if (!publishHistory) {
                        ProcessRecord app = legacyBootstrap ? originalProcess
                                : processFor(info.packageName, componentProcess(info.packageName, info.processName));
                        if (legacyBootstrap) {
                            assignPackage(app, info.packageName, componentProcess(info.packageName, info.processName));
                            bind = app;
                        }
                        if (app != null) {
                            attach(r, app);
                        } else {
                            needProcess = true;
                            for (PendingProcess pending : mStarting.values()) {
                                if (pendingCurrent(pending) && pending.packageName.equals(info.packageName)
                                        && pending.processName.equals(componentProcess(info.packageName, info.processName))) {
                                    r.launchGeneration = pending.exitGeneration; break;
                                }
                            }
                        }
                        if (front != null) {
                            r.waitingFor = front;
                            // Clearing the task already schedules this
                            // activity's finishing pause through finishTogether.
                            if (front.state != State.PAUSING && !clearTop.contains(front)) {
                                pause = front;
                            }
                        } else {
                            launchNow = r.waitingFor == null && app != null && app.ready;
                        }
                    }
                }
                if (publishHistory && (deliverTo != null || reusedTaskTop != null)) {
                    mHiddenTasks.remove(taskId);
                    focusTaskLocked(taskId);
                }
                // A new task cannot return a result to its launching Activity. Reusing
                // an existing instance also completes this launch's result with cancellation.
                // Capture the admitted recipient process before invoking any lifecycle work.
                cancelResult = resultRecipient != null && effectiveRequestCode >= 0
                        && ((launchFlags & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                                || deliverTo != null || reusedTaskTop != null);
                if (cancelResult) resultProcess = review == null ? resultRecipient.app : null;
            }
        } finally {
            if (!startGrantsKept) revokeActivityResultGrants(startGrants.published());
        }
        if (cancelResult) {
            deliverResult(resultRecipient, new ResultInfo(effectiveResultWho, effectiveRequestCode,
                    android.app.Activity.RESULT_CANCELED, null, null), null, null, resultProcess);
        }
        if (reusedTaskTop != null) {
            int taskId = reusedTaskTop.taskId;
            if (!clearTop.isEmpty()) {
                finishTogether(resetTaskRoot, clearTop, "reset-task", android.app.Activity.RESULT_CANCELED, null);
                synchronized (this) { reusedTaskTop = topOf(taskId); }
            }
            started[0] = reusedTaskTop;
            if (!publishHistory) moveTaskToFront(taskId, requiredTask, false, true);
            applyAppWindows();
            return ActivityManager.START_TASK_TO_FRONT;
        }
        if (deliverTo != null) {
            started[0] = deliverTo;
            SystemServer.log("START u0 {" + launch.toShortString(false, true, true, false)
                    + "} from " + callerName(callingPackage, callingPid)
                    + (clearTop.isEmpty() ? ": delivered to the top activity " + deliverTo.name()
                            + " (singleTop)" : ": delivered to " + deliverTo.name()
                            + " (clear top: the " + clearTop.size() + " above it finish)"));
            if (!clearTop.isEmpty()) finishTogether(clearTop.get(0), clearTop,
                    "clear-top", android.app.Activity.RESULT_CANCELED, null);
            // The authenticated request was accepted above. CLEAR_TOP may itself
            // finish the sender/IntentSender holder; that must not erase this
            // delivery. Creator code/capability and target generations remain live.
            deliverNewIntent(deliverTo, launch, callingPackage, sourceLifetime, callerSnapshot);
            if (!publishHistory) moveTaskToFront(deliverTo.taskId, requiredTask, false, true);
            applyAppWindows();
            return ActivityManager.START_DELIVERED_TO_TOP;
        }
        started[0] = r;
        ActivityRecord launchResultTarget = r.resultTo;
        SystemServer.log("START u0 {" + launch.toShortString(false, true, true, false) + "} from "
                + callerName(callingPackage, callingPid) + ": task " + r.taskId
                + (r.app != null ? ", in " + r.app : ", waiting for a process")
                + (r.waitingFor != null ? ", after pausing " + r.waitingFor.name() : "")
                + (r.translucent ? ", translucent or floating (the activity below stays"
                        + " visible)" : "")
                + (launchResultTarget != null ? ", result to " + launchResultTarget.name() + " (request "
                        + r.requestCode + ")" : ""));
        if (!clearTop.isEmpty()) finishTogether(clearTop.get(0), clearTop, "clear-task-history",
                android.app.Activity.RESULT_CANCELED, null);
        if (bind != null) bindApplication(bind);
        if (needProcess) startProcess(info.packageName, componentProcess(info.packageName, info.processName),
                "activity " + r.name(), sourceWindowMode);
        if (pause != null) pause(pause, false);
        if (launchNow) realStartActivity(r);
        for (ActivityRecord a : reconfigure) ensureConfiguration(a);
        if (!r.deferredHistory) updateTopResumed();
        return ActivityManager.START_SUCCESS;
        }
    }

    private static String callerName(String callingPackage, int callingPid) {
        return callingPackage != null ? callingPackage : "pid " + callingPid;
    }

    /** ActivityStarter's manifest/document flags for ordinary, batch and AppTask launches. */
    private static int taskLaunchFlags(ActivityInfo info, Intent intent, ActivityRecord source,
            boolean inAppTask, boolean forResult) {
        int flags = intent.getFlags();
        boolean single = info.launchMode == ActivityInfo.LAUNCH_SINGLE_TASK
                || info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE;
        if (single && (flags & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0) {
            flags &= ~(Intent.FLAG_ACTIVITY_NEW_DOCUMENT | Intent.FLAG_ACTIVITY_MULTIPLE_TASK);
        } else if (info.documentLaunchMode == ActivityInfo.DOCUMENT_LAUNCH_INTO_EXISTING
                || info.documentLaunchMode == ActivityInfo.DOCUMENT_LAUNCH_ALWAYS) {
            flags |= Intent.FLAG_ACTIVITY_NEW_DOCUMENT;
        } else if (info.documentLaunchMode == ActivityInfo.DOCUMENT_LAUNCH_NEVER
                && (info.launchMode != ActivityInfo.LAUNCH_SINGLE_INSTANCE_PER_TASK
                    || (flags & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0)) {
            flags &= ~(Intent.FLAG_ACTIVITY_NEW_DOCUMENT | Intent.FLAG_ACTIVITY_MULTIPLE_TASK);
        }
        // AppTask supplies a task without a source activity. That does not, by
        // itself, make the request NEW_TASK; document/per-task modes still do.
        // A singleTask or singleInstance activity started for a result is not a new
        // task: ActivityStarter keeps it in the caller's task so the result can come
        // back (resolveReusableTask and computeTargetTask skip the task search when
        // resultTo is set), and sendNewTaskResultRequestIfNeeded cancels the result
        // only for a NEW_TASK the caller itself put on the Intent. Adding the flag
        // here canceled the result at once: CubeStation's UnityPlayerActivity opens
        // its singleTask LoginActivity for a result and finishes itself on a cancel,
        // so the app closed as soon as the login was done.
        if (!inAppTask && (source == null || source.info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE
                    || single && !forResult)
                || info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE_PER_TASK
                || (flags & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0 && !forResult) {
            flags |= Intent.FLAG_ACTIVITY_NEW_TASK;
        }
        if ((flags & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                && info.documentLaunchMode == ActivityInfo.DOCUMENT_LAUNCH_ALWAYS) {
            flags |= Intent.FLAG_ACTIVITY_MULTIPLE_TASK;
        }
        return flags;
    }

    /** ActivityStarter's source/NEW_TASK choice, shared by single launches and batches. */
    private int findLaunchTaskId(ActivityInfo info, Intent intent, ActivityRecord source, int requestedTask) {
        if (requestedTask >= 0 && topOf(requestedTask) != null) return requestedTask;
        int flags = intent.getFlags();
        boolean singleTask = info.launchMode == ActivityInfo.LAUNCH_SINGLE_TASK
                || info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE;
        if ((flags & Intent.FLAG_ACTIVITY_NEW_TASK) == 0 && source != null
                && !source.finishing && mActivities.contains(source)) return source.taskId;
        if ((flags & Intent.FLAG_ACTIVITY_MULTIPLE_TASK) == 0 || singleTask) {
            int affinityTask = -1;
            for (int i = mTaskOrder.size() - 1; i >= 0; i--) {
                int task = mTaskOrder.get(i);
                if (info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE) {
                    if (belowInTask(task, intent.getComponent()) != null) return task;
                    continue;
                }
                ActivityRecord root = rootOf(task);
                // A singleInstance activity owns its task. Its affinity can
                // never make that task a destination for a different activity.
                if (root == null || root.info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE) {
                    continue;
                }
                boolean component = root.component().equals(intent.getComponent());
                if (info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE_PER_TASK && !component) continue;
                if ((flags & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0) {
                    if ((root.intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0
                            && component && java.util.Objects.equals(root.intent.getData(), intent.getData())) return task;
                } else if ((root.intent.getFlags() & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) == 0) {
                    if (component) return task;
                    // Android scopes the affinity name to the admitted app UID.
                    // Use the task's retained identity, as Up navigation does.
                    AppTaskRecord identity = mAppTasks.get(task);
                    if (affinityTask < 0 && info.taskAffinity != null && identity != null
                            && identity.available(mPm)
                            && identity.matchesAffinity(info.applicationInfo.uid, info.taskAffinity)) {
                        affinityTask = task;
                    }
                }
            }
            if (affinityTask >= 0) return affinityTask;
        }
        return mNextTaskId++;
    }

    private ActivityRecord rootOf(int taskId) {
        for (ActivityRecord activity : mActivities) {
            if (activity.taskId == taskId && !activity.finishing && activity.state != State.DESTROYED) return activity;
        }
        return null;
    }

    /** Caller activity authority for mode inheritance only. Guarded by this. */
    private String sourceWindowMode(IApplicationThread caller, String packageName,
            ActivityRecord source, int callingPid, boolean noSourceToken,
            String targetPackage, String targetProcess) {
        if (source == null && noSourceToken && caller != null && packageName != null) {
            ProcessRecord process = processByPid(callingPid);
            if (process == null || process.exiting || process.thread == null
                    || !packageName.equals(process.packageName)
                    || !caller.asBinder().equals(process.thread.asBinder())) {
                traceActivityMode(source, process, noSourceToken, false, false, null,
                        targetPackage, targetProcess);
                return null;
            }
            // Context/Application.startActivity has no result token. Its app must
            // currently own the front activity of a non-hidden task. A service or
            // provider process with no foreground/launching activity cannot inherit.
            for (int i = mActivities.size() - 1; i >= 0; i--) {
                ActivityRecord candidate = mActivities.get(i);
                if (candidate.app != process || candidate.finishing
                        || !packageName.equals(candidate.info.packageName)
                        || mHiddenTasks.contains(candidate.taskId)
                        || topOf(candidate.taskId) != candidate) continue;
                if (candidate.state == State.LAUNCHING || candidate.state == State.RESUMING
                        || candidate.state == State.RESUMED) {
                    source = candidate;
                    break;
                }
            }
        }
        boolean sourceLive = source != null && source.app != null && source.app.thread != null
                && !source.finishing && source.state != State.DESTROYED && !source.app.exiting
                && mActivities.contains(source) && mProcesses.contains(source.app);
        if (!sourceLive || !source.info.packageName.equals(packageName)
                || !source.info.packageName.equals(source.app.packageName)) {
            traceActivityMode(source, source != null ? source.app : processByPid(callingPid),
                    noSourceToken, false, sourceLive, null, targetPackage, targetProcess);
            return null;
        }
        boolean internalAuthenticator = mAccountCompletion.get() != null
                && callingPid == android.os.Process.myPid();
        boolean authenticated = internalAuthenticator || caller != null && source.app.pid == callingPid
                && caller.asBinder().equals(source.app.thread.asBinder());
        String mode = authenticated ? com.gesher.app.window.WindowMode.parse(
                source.activityWindowMode != null ? source.activityWindowMode : source.app.windowMode) : null;
        traceActivityMode(source, source.app, noSourceToken, authenticated, true, mode,
                targetPackage, targetProcess);
        return mode;
    }

    /** Opt-in diagnostics contain only public identity, enums and policy booleans. */
    private void traceActivityMode(ActivityRecord source, ProcessRecord process, boolean noToken,
            boolean authenticated, boolean live, String inherited, String target, String targetProcess) {
        if (!"1".equals(System.getenv("GESHER_TRACE_ACTIVITY_MODE"))) return;
        SystemServer.log("activity-mode source-package=" + (process != null ? process.packageName : null)
                + " source-process=" + (process != null ? process.processName : null)
                + " target-package=" + target + " target-process=" + targetProcess
                + " resultTo-null=" + noToken + " source-state=" + (source != null ? source.state : null)
                + " source-mode=" + (process != null ? process.windowMode : null)
                + " source-authenticated=" + authenticated + " source-live=" + live
                + " explicit-target=" + WindowManagerService.windowMode(target)
                + " inherited=" + inherited);
    }

    /**
     * The live standalone admission of an APK that shares this process and calls through
     * a local Binder call: that app, never the Android system caller.
     */
    private ApkPackage inProcessCaller(IApplicationThread caller, String callingPackage,
            ProcessRecord originalProcess, int originalPid, int originalUid) {
        synchronized (this) {
            ApkPackage owner = originalProcess == null ? null : originalProcess.packageCode;
            if (originalProcess == null || originalProcess.inProcessActivityState == null
                    || !originalProcess.ready || processByPid(originalPid) != originalProcess
                    || originalProcess.uid != originalUid || owner == null
                    || owner.uid() != originalUid || mPm.get(owner.packageName) != owner
                    || mPm.isRemovalPending(owner.packageName)
                    || !owner.matchesEnabledApplication(0)
                    || originalProcess.enabledProcessLifetime != null
                        && !originalProcess.enabledProcessLifetime.getAsBoolean()
                    || caller == null || originalProcess.thread == null
                    || !originalProcess.thread.asBinder().equals(caller.asBinder())) {
                throw new SecurityException("Native consent request requires its live standalone admission");
            }
            ApkPackage claimed = mPm.get(callingPackage);
            if (!owner.packageName.equals(callingPackage)
                    && (claimed == null || claimed.uid() != owner.uid())) {
                throw new SecurityException("Native consent caller cannot act for another package");
            }
            return owner;
        }
    }

    /**
     * Android's package installer for an install request (PackageInstallerService.INSTALL_START).
     * The install belongs to the verified caller: a PendingIntent's validated creator, or the
     * attached package of the calling process. A claimed callingPackage never selects it.
     */
    private int startInstallRequest(IApplicationThread caller, Intent intent, String resolvedType,
            String callingPackage, String verifiedCaller, boolean internalCreator, ApkPackage creatorCode,
            java.util.function.BooleanSupplier delegated, ProcessRecord originalProcess, int originalPid,
            int originalUid, IBinder resultToToken, String resultWho, int requestCode) {
        ApkPackage installer;
        ProcessRecord source;
        if (internalCreator) {
            if (delegated == null || !delegated.getAsBoolean() || creatorCode == null) {
                return ActivityManager.START_CANCELED;
            }
            installer = creatorCode;
            source = mVerifiedIntentSenderSource.get();
        } else {
            if (verifiedCaller != null) {
                installer = authenticatedPackageCodeForPid(originalPid, originalUid);
                if (installer == null || !verifiedCaller.equals(installer.packageName)) {
                    throw new SecurityException("Install request caller is not its attached package");
                }
            } else if (originalPid == android.os.Process.myPid()
                    && originalUid >= android.os.Process.FIRST_APPLICATION_UID) {
                installer = inProcessCaller(caller, callingPackage, originalProcess, originalPid, originalUid);
            } else {
                // The host itself has no application identity to install as.
                SystemServer.log("startActivity: install request without an application caller");
                return ActivityManager.START_CANCELED;
            }
            source = originalProcess;
        }
        var visit = new InstallConfirmationVisit(resultToToken, source, resultWho, requestCode);
        return mPm.packageInstallerService().startInstallIntent(intent, resolvedType, installer, visit);
    }

    /** How many activities an App Links start could go to after approval (docs/app-links.md). */
    private int appLinkChoices(Intent intent, String resolvedType) {
        return mPm.queryIntentActivities(intent, resolvedType, PackageManager.MATCH_DEFAULT_ONLY, 0)
                .getList().size();
    }

    private ActivityInfo resolve(Intent intent, String resolvedType, boolean defaultOnly) {
        intent = resolutionIntent(intent);
        long flags = PackageManager.GET_META_DATA | PackageManager.GET_SHARED_LIBRARY_FILES;
        ActivityInfo info;
        if (intent.getComponent() != null) {
            info = mPm.getActivityInfo(intent.getComponent(), flags, 0);
        } else {
            // A web link always resolves as a default action, as ActivityTaskSupervisor's
            // resolveIntent asks, whoever starts it (an app, a PendingIntent or the host):
            // App Links approval then decides it (docs/app-links.md). Only the launcher's
            // MAIN/LAUNCHER resolution keeps filters without CATEGORY_DEFAULT.
            boolean web = intent.isWebIntent();
            ResolveInfo ri = mPm.resolveIntent(intent, resolvedType,
                    flags | (defaultOnly || web ? PackageManager.MATCH_DEFAULT_ONLY : 0), 0);
            info = ri != null ? ri.activityInfo : null;
        }
        if (info == null) return null;
        // The Windows default browser (BrowserPackageSupport) has no activity to run: the
        // start delegates the URL to Windows, as when nothing resolves it.
        if (BrowserPackageSupport.isBrowserPackage(info.packageName)) return null;
        // Likewise Windows' mailto/tel/sms/geo handlers (WindowsUriHandlers).
        if (WindowsUriHandlers.isHandlerPackage(info.packageName)
                && mPm.get(WindowsUriHandlers.PACKAGE) == null) return null;
        info = new ActivityInfo(info);
        if (info.applicationInfo == null) {
            info.applicationInfo = mPm.getApplicationInfo(info.packageName, flags, 0);
        }
        return info;
    }

    /** An unresolved app-specific or filter-constrained request must not become a shell launch. */
    private boolean canDelegateExternalUrl(Intent intent, String resolvedType) {
        Intent target = resolutionIntent(intent);
        if (WindowsUriHandlers.handlesScheme(intent.getScheme())) {
            // Only what PackageManager resolves to Windows' handler: Windows has one
            // registered for the scheme now, and the request names that activity or
            // matches its filter. A selector may choose the activity, but the outer
            // intent's payload must belong to that same handler.
            return mPm.get(WindowsUriHandlers.PACKAGE) == null
                    && mPm.uriHandlers().canDelegate(intent, resolvedType,
                            PackageManager.MATCH_DEFAULT_ONLY);
        }
        return mPm.get(BrowserPackageSupport.PACKAGE) == null
                && !BrowserPackageSupport.queryIntentActivities(target, resolvedType,
                        PackageManager.MATCH_DEFAULT_ONLY).isEmpty();
    }

    private static Intent resolutionIntent(Intent intent) {
        return intent.getComponent() == null && intent.getSelector() != null ? intent.getSelector() : intent;
    }

    /**
     * The topmost live history record of {@code component}, including a record
     * whose client has not been created yet; or null. Guarded by this.
     */
    private ActivityRecord belowInTask(int taskId, ComponentName component) {
        for (int i = mActivities.size() - 1; i >= 0; i--) {
            ActivityRecord a = mActivities.get(i);
            if (a.taskId != taskId || a.finishing || a.state == State.DESTROYED) {
                continue;
            }
            if (a.component().equals(component)) return a;
        }
        return null;
    }

    /** Collect launch-reset finishes above the retained root. Guarded by this. */
    private void collectTaskLaunchFinishesLocked(ActivityRecord root, boolean clearTaskOnLaunch,
            List<ActivityRecord> selected) {
        List<ActivityRecord> history = new ArrayList<>();
        int clearCount = 0;
        for (int i = mActivities.size() - 1; i >= 0; i--) {
            ActivityRecord activity = mActivities.get(i);
            if (activity == root) break;
            if (activity.taskId != root.taskId || activity.finishing || activity.state == State.DESTROYED) continue;
            history.add(activity);
            // CLEAR_WHEN_TASK_RESET shares NEW_DOCUMENT's bit. A document launched
            // for a result can stay in its caller's task; Android clears it and
            // every activity above it when that task is reset.
            if ((activity.intent.getFlags() & Intent.FLAG_ACTIVITY_CLEAR_WHEN_TASK_RESET) != 0) {
                clearCount = history.size();
            }
        }
        List<ActivityRecord> replies = new ArrayList<>();
        for (int i = 0; i < history.size(); i++) {
            ActivityRecord activity = history.get(i);
            if (i < clearCount) {
                selected.add(activity);
                continue;
            }
            boolean finishOnLaunch = (activity.info.flags & ActivityInfo.FLAG_FINISH_ON_TASK_LAUNCH) != 0;
            if (!finishOnLaunch && activity.resultTo != null) {
                // Reset follows the reply chain to its owner. A chain owned by the root stays.
                replies.add(activity);
                continue;
            }
            boolean reparentOnLaunch = (activity.info.flags & ActivityInfo.FLAG_ALLOW_TASK_REPARENTING) != 0
                    && activity.info.taskAffinity != null && !activity.info.taskAffinity.equals(root.info.taskAffinity);
            if (finishOnLaunch || (clearTaskOnLaunch && !reparentOnLaunch)) {
                selected.addAll(replies);
                selected.add(activity);
            }
            replies.clear();
        }
        collectClearedAffinityActivitiesLocked(root.taskId, clearTaskOnLaunch, selected);
    }

    /** Reset finishes activities a lower task would otherwise move here. Guarded by this. */
    private void collectClearedAffinityActivitiesLocked(int targetId, boolean forceReset,
            List<ActivityRecord> selected) {
        AppTaskRecord target = mAppTasks.get(targetId);
        if (target == null || target.affinity == null) return;
        int targetIndex = mTaskOrder.indexOf(targetId);
        for (int i = targetIndex - 1; i >= 0; i--) {
            int taskId = mTaskOrder.get(i);
            ActivityRecord donorRoot = rootOf(taskId);
            if (donorRoot == null) continue;
            Set<ActivityRecord> finishes = new java.util.LinkedHashSet<>();
            for (ActivityRecord activity : mActivities) {
                if (activity.taskId != taskId || activity == donorRoot || activity.finishing
                        || activity.state == State.DESTROYED) continue;
                if (activity.resultTo != null) {
                    // Keep each reply attached to the actual activity which requested it.
                    if (finishes.contains(activity.resultTo)) finishes.add(activity);
                } else if ((activity.info.flags & ActivityInfo.FLAG_ALLOW_TASK_REPARENTING) != 0
                        && activity.info.taskAffinity != null
                        && target.matchesAffinity(activity.info.applicationInfo.uid, activity.info.taskAffinity)
                        && (forceReset || (activity.info.flags & ActivityInfo.FLAG_FINISH_ON_TASK_LAUNCH) != 0)) {
                    finishes.add(activity);
                }
            }
            List<ActivityRecord> fromDonor = new ArrayList<>(finishes);
            java.util.Collections.reverse(fromDonor);
            selected.addAll(fromDonor);
        }
    }

    /** The task's top activity that is not finishing, or null. Guarded by this. */
    private ActivityRecord topOf(int taskId) {
        for (int i = mActivities.size() - 1; i >= 0; i--) {
            ActivityRecord a = mActivities.get(i);
            if (a.taskId == taskId && !a.finishing && a.state != State.DESTROYED) return a;
        }
        return null;
    }

    /**
     * The activity in front in {@code except}'s task, other than {@code except}: resumed or on
     * its way to it, or being paused. Each visible task has one (multi-resume, as Android 10
     * and later resume the top activity of each visible task: windows3 track). Guarded by
     * this.
     */
    private ActivityRecord front(ActivityRecord except) {
        for (int i = mActivities.size() - 1; i >= 0; i--) {
            ActivityRecord a = mActivities.get(i);
            if (a == except || a.app == null || a.taskId != except.taskId) continue;
            switch (a.state) {
                case LAUNCHING:
                case RESUMING:
                case RESUMED:
                    if (!a.finishing) return a;
                    break;
                case PAUSING:
                    return a;
                default:
                    break;
            }
        }
        return null;
    }

    private static String processKey(String packageName, String processName) {
        return packageName + "\n" + processName;
    }

    String componentProcess(String packageName, String declared) {
        if (declared == null || declared.isEmpty()) {
            ApplicationInfo ai = mPm.getApplicationInfo(packageName, 0, 0);
            declared = ai != null ? ai.processName : null;
        }
        if (declared == null || declared.isEmpty()) return packageName;
        return declared.charAt(0) == ':' ? packageName + declared : declared;
    }

    private ProcessRecord processFor(String packageName) {
        return processFor(packageName, componentProcess(packageName, null));
    }

    private ProcessRecord processFor(String packageName, String processName) {
        for (ProcessRecord p : mProcesses) {
            if (packageName.equals(p.packageName) && !p.exiting && !p.dead && !p.pidSuperseded
                    && (p.packageCode == null || p.packageCode == mPm.get(packageName))
                    && (p.enabledProcessLifetime == null || p.enabledProcessLifetime.getAsBoolean())
                    && processName.equals(componentProcess(p.packageName, p.processName))) return p;
        }
        return null;
    }

    /**
     * The package of the attached process that owns {@code pid}, until that process dies.
     * A process told to exit (idle exit, a closed last window, force-stop) still runs
     * app code until it is gone: Application.onTerminate, queued main-looper work,
     * listeners. On Android its calls keep their Binder UID identity until the kernel
     * reaps it, so system services answer them instead of failing with a
     * SecurityException that the app would turn into a crash. Lifecycle admission
     * (new work for an exiting process) is decided elsewhere, through
     * {@link #callerProcess}. Only the latest accepted attachment owns the PID: its
     * exit, death or removal must never restore an older record's package identity.
     */
    synchronized String authenticatedPackageForPid(int pid) {
        ProcessRecord app = attachedProcessByPid(pid);
        return app != null && !app.dead ? app.packageName : null;
    }

    /** Capture current installed code, so a later name lookup cannot adopt a replacement. */
    synchronized ApkPackage authenticatedPackageCodeForPid(int pid, int uid) {
        // A scheduled exit does not end the identity of an attached, live process.
        ProcessRecord app = attachedProcessByPid(pid);
        ApkPackage code = app == null || app.dead ? null : app.packageCode;
        return code != null && app.uid == uid && code.uid() == uid
                && code.packageName.equals(app.packageName) && mPm.get(code.packageName) == code
                && !mPm.isRemovalPending(code.packageName) ? code : null;
    }

    /** Windows process generation of the admitted Binder caller. */
    synchronized long authenticatedStartTime(int pid, int uid) {
        ApkPackage code = authenticatedPackageCodeForPid(pid, uid);
        ProcessRecord process = code == null ? null : attachedProcessByPid(pid);
        return process == null ? 0 : process.nativeStartTime;
    }

    /** One-time enrollment in a mode that already permits real self-attachment. */
    private synchronized boolean legacyBootstrapProcess(ProcessRecord app,
            IApplicationThread thread, int pid, int uid) {
        // Match attachApplication's startSeq==0 admission: a configured starter
        // may coexist with legacy self-launches in the nonprotected mode. The
        // protected spawner-owned device still requires a verified start sequence.
        return (mStarter == null || !GmsSignatureSpoofing.isEnabled())
                && app != null && thread != null && app.thread != null
                && mProcesses.contains(app) && processByPid(pid) == app
                && app.pid == pid && app.uid == uid && !app.exiting && !app.spawned
                && !app.ready && app.startSeq == 0 && app.packageName == null && app.processName == null
                && app.thread.asBinder().equals(thread.asBinder());
    }

    /** Binds an attached process to a package without reusing an older start's exit. Guarded by this. */
    private void assignPackage(ProcessRecord app, String packageName, String processName) {
        app.packageName = packageName;
        app.processName = processName;
        if (!app.spawned) {
            app.separateWindows = com.gesher.app.window.AppWindows.separate(packageName);
            com.gesher.app.window.AppWindows.started(packageName, app.separateWindows);
        }
        if (app.packageCode == null) app.packageCode = mPm.get(packageName);
        if (app.enabledProcessLifetime == null && app.packageCode != null) {
            app.enabledProcessLifetime = app.packageCode.enabledProcessLifetime();
        }
        if (app.startSeq == 0) {
            app.startSeq = mNextStartSeq++;
            mExitStatus.started(processKey(packageName, processName), app.startSeq);
        }
        if (app.exitGeneration == null) {
            app.exitGeneration = mExitStatus.capture(processKey(packageName, processName), app.startSeq);
        }
        mExitStatus.bind(processKey(packageName, processName), app.startSeq, app.pid);
    }

    /**
     * A process that attached by itself and has no package yet: the one that asked
     * ({@code preferredPid}), else, when this server cannot start processes, the first.
     */
    private ProcessRecord unassignedProcess(int preferredPid) {
        ProcessRecord first = null;
        for (ProcessRecord p : mProcesses) {
            if (p.packageName != null || p.pidSuperseded || p.exiting || p.dead) continue;
            if (p.pid == preferredPid) return p;
            if (first == null) first = p;
        }
        return mStarter == null ? first : null;
    }

    /** Whether a process for the package is being started. Guarded by this. */
    private boolean starting(String packageName) {
        return starting(packageName, componentProcess(packageName, null));
    }

    private boolean starting(String packageName, String processName) {
        for (PendingProcess p : mStarting.values()) {
            if (pendingCurrent(p) && p.packageName.equals(packageName)
                    && p.processName.equals(processName)) return true;
        }
        return false;
    }

    private boolean pendingCurrent(PendingProcess pending) {
        return !mDeviceStopping && !pending.cancelled && pending.owner != null
                && mPm.get(pending.packageName) == pending.owner
                && !mPm.isRemovalPending(pending.packageName)
                && !mPm.permissions().isReviewRequired(pending.owner)
                && pending.enabledLifetime != null && pending.enabledLifetime.getAsBoolean();
    }

    /**
     * ProcessList.startProcessLocked: starts a process for {@code packageName} unless one
     * runs or is starting. The process attaches with its start sequence number
     * ({@link #attachApplication}). Without a process starter, a process has to attach by
     * itself.
     */
    void startProcess(String packageName, String reason) {
        startProcess(packageName, componentProcess(packageName, null), reason);
    }

    void startProcess(String packageName, String processName, String reason) {
        startProcess(packageName, processName, reason, null);
    }

    /** Guarded by this: pending starts participate before either child can attach. */
    private boolean appWindowModeForStartLocked(String packageName) {
        for (ProcessRecord process : mProcesses) {
            if (packageName.equals(process.packageName)) return process.separateWindows;
        }
        for (PendingProcess pending : mStarting.values()) {
            if (packageName.equals(pending.packageName)) return pending.separateWindows;
        }
        return com.gesher.app.window.AppWindows.saved(packageName);
    }

    /** The spawner consumes the exact pending admission, not a later saved preference. */
    synchronized List<String> appWindowsEnvironment(String packageName, long startSeq) {
        PendingProcess pending = mStarting.get(startSeq);
        if (pending == null || !packageName.equals(pending.packageName) || !pendingCurrent(pending)) {
            throw new IllegalStateException("App windows mode has no current process admission");
        }
        return com.gesher.app.window.AppWindows.environment(pending.separateWindows);
    }

    /** Guarded by this. No separate retained process list or lifetime counter. */
    private void retireAppWindowModeLocked(String packageName) {
        if (packageName == null) return;
        for (ProcessRecord process : mProcesses) {
            if (packageName.equals(process.packageName)) return;
        }
        for (PendingProcess pending : mStarting.values()) {
            if (packageName.equals(pending.packageName)) return;
        }
        com.gesher.app.window.AppWindows.retired(packageName);
    }

    synchronized boolean protectedStartCurrent(ApkPackage pkg, long startSeq) {
        PendingProcess pending = mStarting.get(startSeq);
        return pending != null && pending.owner == pkg && pendingCurrent(pending)
                && !mProtectedStops.containsKey(pkg.packageName);
    }

    private void startProcess(String packageName, String processName, String reason, String sourceMode) {
        ApkPackage requestedOwner = mPm.get(packageName);
        List<PendingWork> unassignedWork = new ArrayList<>();
        List<ActivityRecord> unassignedActivities = new ArrayList<>();
        synchronized (this) {
            for (PendingWork work : mPendingWork) {
                if (work.owner == requestedOwner && work.processName.equals(processName)
                        && work.launchGeneration == null && work.awaitingProcess == null) unassignedWork.add(work);
            }
            for (ActivityRecord activity : mActivities) {
                if (activity.targetCode == requestedOwner && activity.app == null
                        && activity.launchGeneration == null && activity.state == State.INITIALIZING
                        && !activity.deferredHistory && !activity.finishing
                        && componentProcess(packageName, activity.info.processName).equals(processName)) {
                    unassignedActivities.add(activity);
                }
            }
        }
        boolean admitted = false;
        try {
            admitted = beginProcessStart(packageName, processName, reason, sourceMode);
        } finally {
            if (!admitted) {
                List<PendingWork> canceled = new ArrayList<>();
                List<ActivityRecord> failed = new ArrayList<>();
                synchronized (this) {
                    for (PendingWork work : unassignedWork) {
                        if (work.launchGeneration == null && work.awaitingProcess == null
                                && mPendingWork.remove(work)) canceled.add(work);
                    }
                    for (ActivityRecord activity : unassignedActivities) {
                        if (mActivities.contains(activity) && activity.app == null && activity.launchGeneration == null
                                && activity.state == State.INITIALIZING && !activity.finishing) {
                            activity.launchFailed = true;
                            failed.add(activity);
                        }
                    }
                    updateIdle();
                    notifyAll();
                }
                for (PendingWork work : canceled) work.canceled.run();
                for (ActivityRecord activity : failed) {
                    finish(activity, "process-admission-refused", android.app.Activity.RESULT_CANCELED, null);
                }
            }
        }
    }

    /** Returns whether the caller still has a process/attach admission to wait for. */
    private boolean beginProcessStart(String packageName, String processName, String reason, String sourceMode) {
        ProcessStarter starter = mStarter;
        final ApkPackage owner;
        final ApplicationInfo ai;
        final java.util.function.BooleanSupplier enabledLifetime;
        synchronized (mPm) {
            owner = mPm.get(packageName);
            if (owner == null || !owner.matchesEnabledApplication(0) || mPm.isRemovalPending(packageName)
                    || mPm.permissions().isReviewRequired(owner)) return false;
            ai = owner.applicationInfo(0);
            enabledLifetime = owner.enabledProcessLifetime();
        }
        if (starter == null) return true;
        long seq;
        PendingProcess pending;
        synchronized (this) {
            if (mPm.get(packageName) != owner || !owner.matchesEnabledApplication(0)
                    || mPm.isRemovalPending(packageName) || !enabledLifetime.getAsBoolean()
                    || mPm.permissions().isReviewRequired(owner)) return false;
            if (mDeviceStopping || mProtectedStops.containsKey(packageName)) return false;
            if (processFor(packageName, processName) != null || starting(packageName, processName)) return true;
            seq = mNextStartSeq++;
            mExitStatus.started(processKey(packageName, processName), seq);
            WindowManagerService.WindowPolicy policy =
                    WindowManagerService.resolveWindowPolicy(packageName, sourceMode);
            pending = new PendingProcess(packageName, processName, reason, policy.mode, policy.explicit,
                    appWindowModeForStartLocked(packageName));
            pending.owner = owner;
            pending.enabledLifetime = enabledLifetime;
            pending.exitGeneration = mExitStatus.capture(processKey(packageName, processName), seq);
            for (ActivityRecord record : mActivities) {
                if (record.app == null && record.launchGeneration == null
                        && record.state == State.INITIALIZING && !record.finishing && !record.deferredHistory
                        && record.info.packageName.equals(packageName)
                        && componentProcess(packageName, record.info.processName).equals(processName)) {
                    record.launchGeneration = pending.exitGeneration;
                }
            }
            for (PendingWork work : mPendingWork) {
                if (work.launchGeneration == null && work.current(mPm)
                        && work.packageName.equals(packageName) && work.processName.equals(processName)) {
                    work.launchGeneration = pending.exitGeneration;
                }
            }
            if ("1".equals(System.getenv("GESHER_TRACE_ACTIVITY_MODE"))) {
                SystemServer.log("activity-mode process-start target-package=" + packageName
                        + " target-process=" + processName + " explicit-target="
                        + WindowManagerService.windowMode(packageName) + " inherited=" + sourceMode
                        + " resolved=" + policy.mode + " captured-explicit=" + policy.explicit);
            }
            mStarting.put(seq, pending);
            com.gesher.app.window.AppWindows.started(packageName, pending.separateWindows);
            updateIdle();
        }
        int pid;
        try {
            pid = starter.start(packageName, processName, seq, ai != null ? ai.targetSdkVersion : 0,
                    pending.windowMode);
        } catch (Throwable t) {
            SystemServer.log("starting a process for " + packageName + " (" + reason
                    + ") failed: " + t);
            startFailed(seq, pending);
            return false;
        }
        if (pid <= 0) {
            SystemServer.log("process starter returned no PID for " + packageName);
            startFailed(seq, pending); return false;
        }
        synchronized (this) {
            // Spawn retains its original process handle. Capture that handle's identity
            // before publishing pid (attach waits for it) or creating the only exit
            // watcher that can consume the handle. An attach-time PID lookup is too
            // late: an exited child might have been consumed/replaced by then.
            pending.nativeStartTime = Zygote.childStartTime(pid);
            pending.pid = pid;
            mExitStatus.bind(pending.exitGeneration, pid);
            if (!pendingCurrent(pending)) {
                pending.cancelled = true;
                Zygote.killChild(pid, pending.nativeStartTime);
            }
            notifyAll();
        }
        SystemServer.log("starting a process for " + packageName + " (" + reason + "): pid "
                + pid + ", start seq " + seq);
        // A process that dies before it attaches fails what waited for it.
        Thread watch = new Thread(() -> {
            int canceledPolls = 0;
            while (true) {
                int code;
                synchronized (this) {
                    if (mStarting.get(seq) != pending && !pending.cancelled) return;  // attached
                    // exitCode consumes the native handle on completion. Keep
                    // lookup and publication atomic with attach handing it to
                    // processDied's observer, so two readers cannot consume it.
                    code = Zygote.exitCode(pid);
                    if (code != Zygote.STILL_ACTIVE) {
                        if (code == -1) mExitStatus.unavailable(pending.exitGeneration);
                        else mExitStatus.exited(pending.exitGeneration, pid, code);
                    }
                }
                if (code != Zygote.STILL_ACTIVE) {
                    SystemServer.log("process " + pid + " for " + packageName
                            + " exited before attaching" + (code == -1 ? " (OS exit unavailable)"
                                    : " (exit code " + code + ")"));
                    startFailed(seq, pending);
                    return;
                }
                if (pending.cancelled && ++canceledPolls >= 40) {
                    mExitStatus.unavailable(pending.exitGeneration);
                    startFailed(seq, pending); return;
                }
                SystemClock.sleep(250);
            }
        }, "start-watch " + pid);
        watch.setDaemon(true);
        watch.start();
        return true;
    }

    private void startFailed(long seq, PendingProcess pending) {
        java.util.Set<Integer> affectedTasks = new java.util.LinkedHashSet<>();
        List<PendingWork> canceled = new ArrayList<>();
        synchronized (this) {
            if (mStarting.get(seq) != pending) return;
            mExitStatus.unavailable(pending.exitGeneration);
            mStarting.remove(seq);
            retireAppWindowModeLocked(pending.packageName);
            for (int i = mActivities.size() - 1; i >= 0; i--) {
                ActivityRecord r = mActivities.get(i);
                if (r.app == null && !r.deferredHistory && r.launchGeneration == pending.exitGeneration) {
                    r.launchFailed = true;
                    r.state = State.DESTROYED;
                    accountActivityFinished(r);
                    affectedTasks.add(r.taskId);
                    mActivities.remove(i);
                    revokeActivityGrants(r);
                }
            }
            mPendingWork.removeIf(w -> {
                if (w.launchGeneration != pending.exitGeneration) return false;
                canceled.add(w);
                return true;
            });
            updateIdle();
            notifyAll();
        }
        for (PendingWork work : canceled) work.canceled.run();
        for (int taskId : affectedTasks) realizeTaskHistory(taskId);
    }

    /** Whether some activity exists (launching, shown or stopped). Guarded by this. */
    private boolean hasActivityLocked() {
        if (!mActivities.isEmpty()) return true;
        for (ProcessRecord p : mProcesses) {
            if (!p.activities.isEmpty()) return true;
        }
        return false;
    }

    /** A process is being started or has not attached yet. Guarded by this. */
    private boolean startingLocked() {
        if (!mStarting.isEmpty()) return true;
        for (ProcessRecord p : mProcesses) {
            if (!p.ready) return true;
        }
        return false;
    }

    /**
     * Activities and outstanding native UI sessions restart the idle clock.
     * Reservations remain busy even after owner retirement until native cleanup returns.
     * Whether a background process keeps the device busy is asked by {@link #idleSince}.
     * Guarded by this.
     */
    private void updateIdle() {
        noteShortcutForeground(null, 0);
        if (mAm != null) mPm.appOps().requestUidStateRefresh();
        if (hasActivityLocked() || !mIntentChoosers.isEmpty() || !mAccountChoosers.isEmpty()
                || !mExactAlarmSettingsSessions.isEmpty() || !mDocumentPickers.isEmpty()
                || !mNativeUiActivities.isEmpty()) {
            mIdleSince = 0;
        } else if (mIdleSince == 0) {
            mIdleSince = SystemClock.uptimeMillis();
        }
        boolean busy = mIdleSince == 0 || startingLocked();
        if (busy != mDexoptBusy) {
            mDexoptBusy = busy;
            // Publish/wake only: never wait for a compiler while holding ATM.
            Dexopt.activityChanged();
        }
    }

    /**
     * Since when the device is idle (for its idle shutdown); 0 while it is busy.
     *
     * <p>Busy: some activity or native UI session exists, or an app process (GMS's
     * aside, as before) is perceptible to the user without one: it runs a foreground service
     * ({@link ActivityManagerService#keepsDeviceBusy}). Both restart the idle clock. An app
     * process with neither is cached, as Android ranks a process whose activities are gone:
     * it is kept (for a fast relaunch) but does not hold the device, also when it runs a
     * started background service or is bound by the system or by another cached process
     * (a binding from a busy client keeps the device anyway). A process being started (for a
     * job, an alarm, a broadcast) holds the device until it has attached (0 is returned) but
     * does not restart the clock, so a cached app woken every few seconds by its own
     * background work does not keep the device forever.
     */
    long idleSince() {
        List<ProcessRecord> background = new ArrayList<>();
        synchronized (this) {
            updateIdle();
            if (mIdleSince == 0) return 0;
            for (ProcessRecord p : mProcesses) {
                if (p.ready && !p.exiting) background.add(p);
            }
        }
        // Outside the lock, as maybeExit asks keepsAlive: the services take their own.
        boolean busy = false;
        ActivityManagerService am = mAm;
        if (am != null) {
            for (ProcessRecord p : background) {
                if (am.keepsDeviceBusy(p)) {
                    busy = true;
                    break;
                }
            }
        }
        synchronized (this) {
            if (busy) mIdleSince = 0;
            else updateIdle();
            if (mIdleSince == 0 || startingLocked()) return 0;
            // One that attached meanwhile is asked about at the next call.
            for (ProcessRecord p : mProcesses) {
                if (!p.exiting && !background.contains(p)) return 0;
            }
            return mIdleSince;
        }
    }

    /** The exit code of the package's last process, or null if none ended (or unknown). */
    synchronized Integer lastExitCode(String packageName) {
        return mExitStatus.code(processKey(packageName, componentProcess(packageName, null)));
    }

    /** The app processes, for getRunningAppProcesses. */
    synchronized List<ProcessRecord> processes() {
        return new ArrayList<>(mProcesses);
    }

    /**
     * Ends the process if nothing keeps it: no activity, no work waiting for it, nothing the
     * activity manager knows of (services, provider clients). It is told to exit.
     */
    void maybeExit(ProcessRecord app) {
        if (app == null) return;
        // The standalone session owns the manual driver's activity and lifetime;
        // absence from the server's transaction/activity lists is not an idle exit.
        if (app.inProcessActivityState != null) return;
        // Work in it just ended: the idle reaper counts from now.
        app.markActive(SystemClock.uptimeMillis());
        exitIfUnused(app);
    }

    /** {@link #maybeExit} without noting new work (a lingering process asked again). */
    void exitIfUnused(ProcessRecord app) {
        if (app == null || app.inProcessActivityState != null) return;
        synchronized (this) {
            if (app.exiting || !app.ready || !app.activities.isEmpty()) return;
            for (PendingWork w : mPendingWork) {
                if (w.packageName.equals(app.packageName)
                        && w.processName.equals(app.processName)) return;
            }
        }
        if (mAm.keepsAlive(app)) return;
        synchronized (this) {
            if (app.exiting || !app.activities.isEmpty()) return;
            app.exiting = true;
        }
        mAm.processExiting(app);
        SystemServer.log("scheduleExit: " + app + " has no activities, services or provider"
                + " clients left");
        try {
            app.thread.scheduleExit();
        } catch (RemoteException e) {
            SystemServer.log("scheduleExit: " + e);
        }
    }

    private boolean hasPendingWorkLocked(ProcessRecord app) {
        for (PendingWork w : mPendingWork) {
            if (w.packageName.equals(app.packageName) && w.processName.equals(app.processName)) {
                return true;
            }
        }
        return false;
    }

    /** Final validation while service and broadcast admission are frozen by AM. */
    synchronized boolean commitIdleReap(ProcessRecord app, long now, long idleMs) {
        if (app.exiting || !app.ready || !app.spawned || !mProcesses.contains(app)
                || !app.activities.isEmpty() || hasPendingWorkLocked(app)) return false;
        long active = app.lastActive;
        if (now - active < idleMs) return false;
        return mAm.retireUnusedProviders(app, active);
    }

    /**
     * The idle reaper: what OomAdjuster and the low-memory killer do to cached processes
     * (ADR 0082). {@link #maybeExit} ends a process as soon as nothing keeps it; but a
     * process can be kept by something that is no use to anybody (a service bound only by
     * its own process, a provider whose clients released it, a GMS sibling process). This
     * ends the processes this server started that are cached, with no activity, no work
     * waiting, nothing in use ({@link ActivityManagerService#inUse}) and not persistent
     * ({@link ActivityManagerService#isPersistent}), once nothing used them for
     * {@code idleMs}. Whatever needs one again (a service bind, a provider acquisition, a
     * broadcast) starts a new process.
     */
    void reapIdleProcesses(long idleMs) {
        long now = SystemClock.uptimeMillis();
        List<ProcessRecord> candidates = new ArrayList<>();
        synchronized (this) {
            for (ProcessRecord p : mProcesses) {
                if (p.exiting || !p.ready || !p.spawned || p.packageName == null) continue;
                if (!p.activities.isEmpty() || hasPendingWorkLocked(p)) {
                    p.markActive(now);
                    continue;
                }
                candidates.add(p);
            }
        }
        for (ProcessRecord p : candidates) {
            if (mAm.isPersistent(p)) continue;
            if (mAm.inUse(p)) {
                p.markActive(now);
                continue;
            }
            long idle = now - p.lastActive;
            if (idle < idleMs) continue;
            if (!mAm.commitIdleReap(p, now, idleMs)) continue;
            mAm.processExiting(p);
            SystemServer.log("reaping: " + p + " is cached (no activity, nothing in use) and"
                    + " was idle for " + (idle / 1000) + " s");
            try {
                p.thread.scheduleExit();
            } catch (RemoteException e) {
                SystemServer.log("reaping: " + e);
            }
        }
    }

    @FunctionalInterface
    interface IsolationChange {
        void commit() throws java.io.IOException;
    }

    /** Hold publication across retirement so the next process gets only the committed policy. */
    void withStoppedProtectedInstallation(ApkPackage expected, IsolationChange change)
            throws java.io.IOException {
        String name = expected.packageName;
        synchronized (this) {
            if (!SystemServer.isProtectedDevice() || mPm.get(name) != expected
                    || mPm.isRemovalPending(name)) {
                throw new IllegalStateException("Cannot change isolation for a retired installation");
            }
            mProtectedStops.merge(name, 1, Integer::sum);
        }
        try {
            forceStopPackage(name);
            change.commit();
        } finally {
            synchronized (this) {
                mProtectedStops.computeIfPresent(name, (pkg, count) -> count > 1 ? count - 1 : null);
                notifyAll();
            }
        }
    }

    /**
     * Ends the package's processes (an update or an uninstall, as
     * ActivityManagerService.forceStopPackage): the ones this server started are killed,
     * others told to exit; waits up to 5 s for them to go.
     */
    void forceStopPackage(String packageName) {
        List<ProcessRecord> stop = new ArrayList<>();
        ApkPackage installation;
        long stopThrough;
        synchronized (this) {
            installation = SystemServer.isProtectedDevice() ? mPm.get(packageName) : null;
            stopThrough = mNextStartSeq - 1;
            Set<Integer> affectedTasks = new HashSet<>();
            // Force stop removes transient grants both from and to the package,
            // including ownerless grants and packages with no live process.
            // Do this before teardown callbacks can admit a replacement.
            if (mAm != null && mAm.uriGrants() != null) mAm.uriGrants().clearTransient(packageName);
            mPendingWork.removeIf(work -> packageName.equals(work.packageName));
            // Service teardown can synchronously report process death. Retire
            // captured activities first so saved state cannot turn an explicit
            // force stop into ordinary crash restoration.
            for (ActivityRecord activity : mActivities) {
                if (packageName.equals(activity.info.packageName)) {
                    activity.finishing = true;
                    affectedTasks.add(activity.taskId);
                }
            }
            for (ActivityRecord activity : new ArrayList<>(mActivities)) {
                if (activity.app != null || !packageName.equals(activity.info.packageName)) continue;
                activity.finishing = true; activity.state = State.DESTROYED;
                mExitStatus.unavailable(activity.launchGeneration);
                accountActivityFinished(activity); mActivities.remove(activity);
                revokeActivityGrants(activity);
            }
            for (ProcessRecord p : mProcesses) {
                if (packageName.equals(p.packageName)) {
                    p.exiting = true;
                    stop.add(p);
                }
            }
            for (Map.Entry<Long, PendingProcess> entry : new ArrayList<>(mStarting.entrySet())) {
                PendingProcess p = entry.getValue();
                if (!p.packageName.equals(packageName)) continue;
                p.cancelled = true;
                if (p.pid > 0) Zygote.killChild(p.pid, p.nativeStartTime);
                else startFailed(entry.getKey(), p);
            }
            for (int taskId : affectedTasks) {
                if (topOf(taskId) == null) discardAppTaskLocked(taskId);
            }
            if (!affectedTasks.isEmpty()) notifyTaskStackChangedLocked();
            if (installation != null) mProtectedStops.merge(packageName, 1, Integer::sum);
            notifyAll();
        }
        // Also cancel sticky-service restarts when the old process has died.
        try {
            if (mAm != null) mAm.stopServicesForPackage(packageName);
            if (installation != null) Zygote.stopProtectedInstallation(installation, stopThrough);
        } finally {
            if (installation != null) {
                synchronized (this) {
                    mProtectedStops.computeIfPresent(packageName,
                            (name, count) -> count > 1 ? count - 1 : null);
                }
            }
        }
        if (stop.isEmpty()) return;
        SystemServer.log("force-stopping " + packageName);
        endProcesses(stop, 5000);
    }

    /**
     * Android's permission-revocation killUid: retire the affected process generations,
     * retaining normal activity/service recovery. A force-stop would incorrectly cancel
     * unrelated work and prevent that recovery. Never signal a PID reopened by number.
     */
    void killUidForPermissionChange(ApkPackage expected,
            java.util.function.BooleanSupplier stillRevoked) {
        List<ProcessRecord> processes = new ArrayList<>();
        synchronized (this) {
            if (mPm.get(expected.packageName) != expected || mPm.isRemovalPending(expected.packageName)
                    || !stillRevoked.getAsBoolean()) return;
            for (ProcessRecord app : mProcesses) {
                if (app.uid == expected.uid() && !app.dead && !app.exiting && !app.pidSuperseded
                        && app.pid != android.os.Process.myPid()) processes.add(app);
            }
            for (Map.Entry<Long, PendingProcess> entry : new ArrayList<>(mStarting.entrySet())) {
                PendingProcess pending = entry.getValue();
                if (pending.owner == null || pending.owner.uid() != expected.uid()) continue;
                pending.cancelled = true;
                mStarting.remove(entry.getKey());
                retireAppWindowModeLocked(pending.packageName);
                mExitStatus.unavailable(pending.exitGeneration);
                if (pending.pid > 0) Zygote.killChild(pending.pid, pending.nativeStartTime);
                for (PendingWork work : mPendingWork) {
                    if (work.launchGeneration == pending.exitGeneration) work.launchGeneration = null;
                }
                for (ActivityRecord activity : mActivities) {
                    if (activity.app == null && activity.launchGeneration == pending.exitGeneration) {
                        activity.launchGeneration = null;
                    }
                }
            }
            notifyAll();
        }
        for (ProcessRecord app : processes) {
            boolean terminated;
            synchronized (this) {
                if (mPm.get(expected.packageName) != expected || mPm.isRemovalPending(expected.packageName)) return;
                if (!stillRevoked.getAsBoolean()) break;
                if (!mProcesses.contains(app) || app.dead || app.exiting || app.pidSuperseded
                        || attachedProcessByPid(app.pid) != app) continue;
                app.reaped = true;
                app.recoverAfterPidSupersession = false;
                app.exiting = true;
                releaseProcessWorkLocked(app);
                for (ActivityRecord activity : new ArrayList<>(app.activities)) {
                    if (activity.state == State.INITIALIZING && !activity.finishing
                            && activityEnabled(activity)) {
                        app.activities.remove(activity);
                        activity.app = null;
                        activity.launchGeneration = null;
                    }
                }
                terminated = app.spawned && Zygote.killChild(app.pid, app.nativeStartTime);
            }
            try { processDied(app); }
            finally {
                if (!terminated) {
                    try { app.thread.scheduleExit(); }
                    catch (RemoteException ignored) { }
                }
            }
        }
        // A launch retired before attachment has no processDied callback to restart
        // its waiters. Preserve those requests and admit a new generation normally.
        record Restart(ApkPackage owner, String processName) { }
        Map<String, Restart> restart = new java.util.LinkedHashMap<>();
        synchronized (this) {
            if (mPm.get(expected.packageName) != expected || mPm.isRemovalPending(expected.packageName)) return;
            for (PendingWork work : mPendingWork) {
                if (work.owner != null && work.owner.uid() == expected.uid() && work.current(mPm)) {
                    restart.put(processKey(work.packageName, work.processName),
                            new Restart(work.owner, work.processName));
                }
            }
            for (ActivityRecord activity : mActivities) {
                if (activity.targetCode != null && activity.targetCode.uid() == expected.uid()
                        && activity.app == null && activity.state == State.INITIALIZING
                        && !activity.finishing && activityEnabled(activity)) {
                    String name = activity.targetCode.packageName;
                    String process = componentProcess(name, activity.info.processName);
                    restart.put(processKey(name, process), new Restart(activity.targetCode, process));
                }
            }
        }
        for (Restart pending : restart.values()) {
            if (mPm.get(pending.owner.packageName) == pending.owner
                    && !mPm.isRemovalPending(pending.owner.packageName)) {
                startProcess(pending.owner.packageName, pending.processName, "permission change");
            }
        }
    }

    /** Restart existing processes after an enabled-state change, without force-stop state. */
    void restartForEnabledState(ApkPackage expected) {
        restartForEnabledState(expected, () -> true);
    }

    void restartForEnabledState(ApkPackage expected, java.util.function.BooleanSupplier currentChange) {
        List<ProcessRecord> processes = new ArrayList<>();
        java.util.Set<String> restart = new java.util.LinkedHashSet<>();
        synchronized (this) {
            // An event queued before update/uninstall cannot stop its replacement.
            if (mPm.get(expected.packageName) != expected || mPm.isRemovalPending(expected.packageName)
                    || !currentChange.getAsBoolean()) return;
            for (ProcessRecord app : mProcesses) {
                if (expected.packageName.equals(app.packageName) && !app.exiting
                        && !app.dead && !app.pidSuperseded
                        && (app.enabledProcessLifetime == null || !app.enabledProcessLifetime.getAsBoolean())) {
                    processes.add(app);
                }
            }
            for (Map.Entry<Long, PendingProcess> entry : new ArrayList<>(mStarting.entrySet())) {
                PendingProcess pending = entry.getValue();
                if (pending.owner != expected || pending.enabledLifetime == null
                        || pending.enabledLifetime.getAsBoolean()) continue;
                pending.cancelled = true;
                mStarting.remove(entry.getKey());
                retireAppWindowModeLocked(pending.packageName);
                mExitStatus.unavailable(pending.exitGeneration);
                if (pending.pid > 0) Zygote.killChild(pending.pid, pending.nativeStartTime);
                for (ActivityRecord activity : mActivities) {
                    if (activity.app == null && activity.launchGeneration == pending.exitGeneration
                            && activityEnabled(activity)) activity.launchGeneration = null;
                }
                for (PendingWork work : mPendingWork) {
                    if (work.launchGeneration == pending.exitGeneration) work.launchGeneration = null;
                }
            }
            notifyAll();
        }
        for (ProcessRecord app : processes) {
            synchronized (this) {
                // A preceding Binder callback can synchronously retire a later record,
                // replace its PID, or update its package. Recheck at each dispatch.
                if (mPm.get(expected.packageName) != expected || mPm.isRemovalPending(expected.packageName)
                        || !currentChange.getAsBoolean()) return;
                if (!mProcesses.contains(app) || app.exiting || app.dead || app.pidSuperseded
                        || attachedProcessByPid(app.pid) != app
                        || app.enabledProcessLifetime != null && app.enabledProcessLifetime.getAsBoolean()) continue;
                // As cached retirement, keep recovery for still-enabled services.
                app.reaped = true;
                app.recoverAfterPidSupersession = false;
                app.exiting = true;
                releaseProcessWorkLocked(app);
                for (ActivityRecord activity : new ArrayList<>(app.activities)) {
                    if (activity.state == State.INITIALIZING && !activity.finishing && activityEnabled(activity)) {
                        app.activities.remove(activity);
                        activity.app = null;
                        activity.launchGeneration = null;
                    }
                }
                // Native code checks and terminates the same retained child handle
                // under its registry lock. No PID reopen can hit a new OS process;
                // holding ATM here also excludes logical attachment supersession.
                if (app.spawned && Zygote.killChild(app.pid, app.nativeStartTime)) continue;
            }
            // A missing/retired native handle can still have a live application-thread
            // capability (custom starters). Use that exact Binder, never a PID fallback.
            try { app.thread.scheduleExit(); }
            catch (RemoteException ignored) { }
        }
        synchronized (this) {
            if (mPm.get(expected.packageName) != expected || mPm.isRemovalPending(expected.packageName)) return;
            for (PendingWork work : mPendingWork) {
                if (expected.packageName.equals(work.packageName) && work.current(mPm)) restart.add(work.processName);
            }
            for (ActivityRecord activity : mActivities) {
                if (activity.targetCode == expected && activity.app == null && !activity.finishing
                        && activityEnabled(activity)) restart.add(componentProcess(expected.packageName, activity.info.processName));
            }
        }
        for (String process : restart) startProcess(expected.packageName, process, "enabled-state change");
    }

    /** Cancel disabled admission and finish only the affected activities, even with KEEP. */
    void cleanupDisabledPackageComponents(PackageManagerService.EnabledChange change) {
        List<ActivityRecord> finish = new ArrayList<>();
        List<PendingWork> canceled = new ArrayList<>();
        synchronized (this) {
            if (!change.current(mPm)) return;
            mPendingWork.removeIf(work -> {
                boolean disabled = work.component == null
                    ? work.owner == change.pkg && change.disablesApplication(mPm)
                    : change.disables(mPm, work.owner, work.component, work.kind);
                if (disabled) canceled.add(work);
                return disabled;
            });
            for (ActivityRecord activity : mActivities) {
                if (change.disables(mPm, activity.targetCode, activity.info.name, ApkPackage.ComponentKind.ACTIVITY)) finish.add(activity);
            }
            updateIdle();
            notifyAll();
        }
        for (PendingWork work : canceled) work.canceled.run();
        for (ActivityRecord activity : finish) {
            if (change.disables(mPm, activity.targetCode, activity.info.name, ApkPackage.ComponentKind.ACTIVITY)) finishDisabledActivity(activity);
        }
    }

    private void finishDisabledActivity(ActivityRecord activity) {
        synchronized (this) { activity.preserveProcessOnFinish = true; }
        mExitStatus.unavailable(activity.launchGeneration);
        finish(activity, "component disabled", android.app.Activity.RESULT_CANCELED, null, false);
    }

    /** Stable provider dependencies cannot continue using a retired provider capability. */
    void providerDependencyDied(ProcessRecord client, ApkPackage expected) {
        boolean terminated;
        synchronized (this) {
            if (expected == null || mPm.get(expected.packageName) != expected
                    || !mProcesses.contains(client) || client.exiting || client.dead
                    || client.pidSuperseded || attachedProcessByPid(client.pid) != client
                    || client.pid == android.os.Process.myPid()
                    || mAm != null && mAm.isPersistent(client)) return;
            client.reaped = true;
            client.recoverAfterPidSupersession = false;
            client.exiting = true;
            terminated = client.spawned && Zygote.killChild(client.pid, client.nativeStartTime);
        }
        try { processDied(client); }
        finally {
            if (!terminated) {
                try { client.thread.scheduleExit(); }
                catch (RemoteException ignored) { }
            }
        }
    }

    /** Ends every app process (the device shuts down), waiting up to {@code waitMs}. */
    void endAllProcesses(long waitMs) {
        List<ProcessRecord> all;
        synchronized (this) {
            all = new ArrayList<>(mProcesses);
            for (Map.Entry<Long, PendingProcess> entry : new ArrayList<>(mStarting.entrySet())) {
                PendingProcess p = entry.getValue(); p.cancelled = true;
                if (p.pid > 0) Zygote.killChild(p.pid, p.nativeStartTime);
                else startFailed(entry.getKey(), p);
            }
        }
        endProcesses(all, waitMs);
    }

    void stopDeviceProcesses() {
        long stopThrough;
        synchronized (this) {
            mDeviceStopping = true;
            stopThrough = mNextStartSeq - 1;
        }
        // A live native descendant can outlast the Java parent. Retire the
        // ordinary per-install jobs without touching standalone cohost jobs.
        for (ApkPackage pkg : mPm.packages()) {
            Zygote.stopProtectedInstallation(pkg, stopThrough);
        }
        endAllProcesses(5000);
    }

    synchronized void resumeDeviceProcesses() {
        mDeviceStopping = false;
    }

    /** Retire one unresponsive broadcast generation, retaining normal service recovery. */
    void receiverTimedOut(ProcessRecord app) {
        synchronized (this) {
            if (!mProcesses.contains(app)) return;
        }
        SystemServer.log("manifest receiver timeout in " + app);
        // Remove its authenticated PID before a late finishReceiver/new broadcast can
        // reach it. This is unexpected death, not package force-stop: sticky services
        // and bindings retain their ordinary recovery policy.
        try {
            processDied(app);
        } finally {
            if (app.spawned) {
                Zygote.killChild(app.pid, app.nativeStartTime);
            } else {
                try { app.thread.scheduleExit(); }
                catch (RemoteException ignored) { }
            }
        }
    }

    private void endProcesses(List<ProcessRecord> processes, long waitMs) {
        for (ProcessRecord p : processes) {
            synchronized (this) {
                p.recoverAfterPidSupersession = false;
                p.exiting = true;
            }
            if (p.spawned) {
                Zygote.killChild(p.pid, p.nativeStartTime);
            } else {
                try {
                    p.thread.scheduleExit();
                } catch (RemoteException e) {
                    // gone already
                }
            }
        }
        long deadline = SystemClock.uptimeMillis() + waitMs;
        synchronized (this) {
            while (true) {
                boolean left = false;
                for (ProcessRecord p : processes) left |= mProcesses.contains(p);
                long wait = deadline - SystemClock.uptimeMillis();
                if (!left || wait <= 0) break;
                try {
                    wait(wait);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
        }
    }

    void attach(ActivityRecord r, ProcessRecord app) {
        r.app = app;
        if (r.launchGeneration == null) r.launchGeneration = app.exitGeneration;
        app.activities.add(r);
        updateIdle();
    }

    // --- processes (from ActivityManagerService) ---------------------------------------

    /** Records an attachment after all start-sequence and UID checks. Guarded by this. */
    private void registerAttachedProcess(ProcessRecord app) {
        for (ProcessRecord previous : mProcesses) {
            if (previous.pid != app.pid) continue;
            if (!previous.pidSuperseded) {
                previous.recoverAfterPidSupersession = !previous.exiting;
            }
            previous.pidSuperseded = true;
            previous.exiting = true;
        }
        // Keep superseded records until their own death callbacks retire their work.
        // The permanent flag prevents their identity from reviving after app is removed.
        mProcesses.add(app);
    }

    /**
     * IActivityManager.attachApplication: a process this server started for a package
     * ({@code startSeq}), or one that offers itself.
     */
    void attachApplication(IApplicationThread thread, int pid, long startSeq) {
        ProcessRecord app = new ProcessRecord(pid, thread);
        if (startSeq <= 0) {
            // Legacy self-attached applications still need a native process generation
            // before they can own input focus. Unknown identity never grants focus.
            try { app.nativeStartTime = Zygote.startTime(pid); }
            catch (UnsatisfiedLinkError unavailable) { app.nativeStartTime = 0; }
        }
        boolean bind = false;
        synchronized (this) {
            PendingProcess started = startSeq > 0 ? mStarting.get(startSeq) : null;
            if (startSeq > 0) {
                long deadline = SystemClock.uptimeMillis() + 5000;
                while (started != null && started.pid == 0
                        && pendingCurrent(started)
                        && SystemClock.uptimeMillis() < deadline) {
                    try { wait(Math.max(1, deadline - SystemClock.uptimeMillis())); }
                    catch (InterruptedException interrupted) {
                        Thread.currentThread().interrupt();
                        throw new SecurityException("Interrupted process authentication");
                    }
                }
                if (started == null || !pendingCurrent(started) || started.pid != pid
                        || mStarting.get(startSeq) != started) {
                    throw new SecurityException("App process does not match its start sequence");
                }
                ApkPackage expected = mPm.get(started.packageName);
                if (expected == null || started.owner != expected || mPm.isRemovalPending(started.packageName)) {
                    throw new SecurityException("App process belongs to a retired package");
                }
                if (expected.uid() != app.uid) {
                    throw new SecurityException("App Binder UID does not match its package");
                }
                mStarting.remove(startSeq);
            } else if (GmsSignatureSpoofing.isEnabled() && mStarter != null) {
                throw new SecurityException("Protected app processes must be started by the server");
            }
            registerAttachedProcess(app);
            updateIdle();
            String waiting = null;
            String waitingProcess = null;
            if (started != null) {
                app.spawned = true;
                app.nativeStartTime = started.nativeStartTime;
                app.startSeq = startSeq;
                app.exitGeneration = started.exitGeneration;
                app.packageCode = started.owner;
                app.enabledProcessLifetime = started.enabledLifetime;
                app.windowMode = started.windowMode;
                app.windowModeExplicit = started.windowModeExplicit;
                app.separateWindows = started.separateWindows;
                waiting = started.packageName;
                waitingProcess = started.processName;
            } else {
                // A start waiting for a process (none being started for its package): the
                // one asked by this process, else the first.
                for (ActivityRecord r : mActivities) {
                    if (r.app != null || r.deferredHistory || r.state != State.INITIALIZING
                            || !activityEnabled(r)
                            || starting(r.info.packageName, componentProcess(r.info.packageName, r.info.processName))) {
                        continue;
                    }
                    if (r.launchedFromPid == pid) {
                        waiting = r.info.packageName;
                        waitingProcess = componentProcess(r.info.packageName, r.info.processName);
                        break;
                    }
                    if (waiting == null) {
                        waiting = r.info.packageName;
                        waitingProcess = componentProcess(r.info.packageName, r.info.processName);
                    }
                }
                // Else other work waiting for a package's process (a service, a broadcast).
                for (PendingWork w : mPendingWork) {
                    if (waiting != null) break;
                    if (w.current(mPm) && !starting(w.packageName, w.processName)) {
                        waiting = w.packageName;
                        waitingProcess = w.processName;
                    }
                }
            }
            if (waiting != null && processFor(waiting, waitingProcess) == null) {
                assignPackage(app, waiting, waitingProcess);
                for (PendingWork work : mPendingWork) {
                    if (work.owner == app.packageCode && work.processName.equals(app.processName)
                            && work.awaitingProcess == null
                            && (work.launchGeneration == null || work.launchGeneration == app.exitGeneration)) {
                        work.awaitingProcess = app;
                    }
                }
                for (ActivityRecord r : mActivities) {
                    if (r.app == null && !r.deferredHistory && r.state == State.INITIALIZING
                            && app.packageName.equals(r.info.packageName)
                            && app.processName.equals(componentProcess(r.info.packageName, r.info.processName))) {
                        attach(r, app);
                    }
                }
                bind = true;
            }
        }
        try {
            thread.asBinder().linkToDeath(() -> processDied(app), 0);
        } catch (RemoteException e) {
            processDied(app);
            return;
        }
        SystemServer.log("attachApplication: " + app
                + (bind ? "" : ", waiting for an activity start"));
        if (bind) bindApplication(app);
    }

    /** IActivityManager.finishAttachApplication: the process bound its application. */
    void finishAttachApplication(int pid) {
        List<ActivityRecord> launch = new ArrayList<>();
        List<PendingWork> work = new ArrayList<>();
        ProcessRecord app;
        boolean rejected;
        synchronized (this) {
            app = processByPid(pid);
            if (app == null) return;
            rejected = !processBindingCurrent(app);
            if (!rejected) {
                app.markActive(SystemClock.uptimeMillis());
                app.ready = true;
                for (ActivityRecord r : app.activities) {
                    if (r.state == State.INITIALIZING && !r.deferredHistory && r.waitingFor == null
                            && (app.enabledProcessLifetime == null || app.enabledProcessLifetime.getAsBoolean())) launch.add(r);
                }
                for (int i = 0; i < mPendingWork.size(); i++) {
                    PendingWork w = mPendingWork.get(i);
                    if (w.packageName.equals(app.packageName) && w.processName.equals(app.processName)
                            && (!w.current(mPm) || (app.enabledProcessLifetime == null
                                || app.enabledProcessLifetime.getAsBoolean())
                                && (w.awaitingProcess == null || w.awaitingProcess == app)
                                && (w.launchGeneration == null || w.launchGeneration == app.exitGeneration))) {
                        work.add(w);
                        mPendingWork.remove(i--);
                    }
                }
                updateIdle();
            }
        }
        if (rejected) { rejectProcessBinding(app); return; }
        SystemServer.log("finishAttachApplication: " + app);
        for (ActivityRecord r : launch) realStartActivity(r);
        for (PendingWork w : work) {
            if (!app.exiting && !app.dead && w.current(mPm)
                    && (app.enabledProcessLifetime == null || app.enabledProcessLifetime.getAsBoolean())) w.work.accept(app);
            else w.canceled.run();
        }
    }

    /**
     * Runs {@code work} with the process of {@code packageName} once it is attached and
     * bound: now if it is, else when it is (ActivityManagerService would start the
     * process; here it waits for one to attach).
     */
    void withProcess(String packageName, Consumer<ProcessRecord> work) {
        withProcess(packageName, "work for " + packageName, work);
    }

    /** {@link #withProcess(String, Consumer)}, starting a process if none runs. */
    void withProcess(String packageName, String reason, Consumer<ProcessRecord> work) {
        withProcess(packageName, null, reason, work);
    }

    void withProcess(String packageName, String declaredProcess, String reason,
            Consumer<ProcessRecord> work) {
        withProcess(mPm.get(packageName), null, null, declaredProcess, reason, work);
    }

    void withProcess(ApkPackage owner, String component, ApkPackage.ComponentKind kind,
            String declaredProcess, String reason,
            Consumer<ProcessRecord> work) {
        withProcess(owner, component, kind, declaredProcess, reason, work, () -> { });
    }

    void withProcess(ApkPackage owner, String component, ApkPackage.ComponentKind kind,
            String declaredProcess, String reason, Consumer<ProcessRecord> work, Runnable canceled) {
        if (owner == null) { canceled.run(); return; }
        String packageName = owner.packageName;
        String processName = componentProcess(packageName, declaredProcess);
        PendingWork pending = new PendingWork(owner, component, kind, processName, work, canceled);
        ProcessRecord app = null;
        boolean dispatchNow = false, accepted;
        synchronized (this) {
            accepted = pending.current(mPm);
            if (accepted) {
                app = processFor(packageName, processName);
                dispatchNow = app != null && app.ready;
                if (!dispatchNow) {
                    pending.awaitingProcess = app;
                    for (PendingProcess started : mStarting.values()) {
                        if (pendingCurrent(started) && started.packageName.equals(packageName)
                                && started.processName.equals(processName)) {
                            pending.launchGeneration = started.exitGeneration;
                            break;
                        }
                    }
                    mPendingWork.add(pending);
                    updateIdle();
                    SystemServer.log("waiting for a process of " + packageName);
                } else {
                    app.markActive(SystemClock.uptimeMillis());
                }
            }
        }
        if (!accepted) {
            canceled.run();
        } else if (app == null) {
            startProcess(packageName, processName, reason);
        } else if (dispatchNow) {
            if (!app.exiting && !app.dead && pending.current(mPm)
                    && (app.enabledProcessLifetime == null || app.enabledProcessLifetime.getAsBoolean())) work.accept(app);
            else canceled.run();
        }
        // Review or replacement can invalidate admission before a start publishes
        // its generation, or while an attached process is still awaiting its bind.
        if (accepted && !dispatchNow) cancelInvalidProcessWork(owner, processName);
    }

    private void cancelInvalidProcessWork(ApkPackage owner, String processName) {
        cancelProcessWork(owner, processName, null);
    }

    /** Intentional permission/enabled-state retirement preserves work for a new process. */
    private void releaseProcessWorkLocked(ProcessRecord app) {
        for (PendingWork work : mPendingWork) {
            if (work.awaitingProcess == app || work.launchGeneration != null
                    && work.launchGeneration == app.exitGeneration) {
                work.awaitingProcess = null;
                work.launchGeneration = null;
            }
        }
    }

    private void cancelProcessWork(ApkPackage owner, String processName, ProcessRecord rejected) {
        List<PendingWork> canceled = new ArrayList<>();
        synchronized (this) {
            mPendingWork.removeIf(work -> {
                if (work.owner != owner || !work.processName.equals(processName)) return false;
                boolean belongsToRejected = rejected != null && (work.awaitingProcess == rejected
                        || work.launchGeneration != null && work.launchGeneration == rejected.exitGeneration);
                if (work.current(mPm) && !belongsToRejected) return false;
                canceled.add(work);
                return true;
            });
            updateIdle();
            notifyAll();
        }
        for (PendingWork work : canceled) work.canceled.run();
    }

    private boolean processBindingCurrent(ProcessRecord app) {
        return app.packageCode != null && app.packageCode == mPm.get(app.packageName)
                && !mPm.isRemovalPending(app.packageName) && !mPm.permissions().isReviewRequired(app.packageCode)
                && (app.enabledProcessLifetime == null || app.enabledProcessLifetime.getAsBoolean());
    }

    private void rejectProcessBinding(ProcessRecord app) {
        synchronized (this) { app.exiting = true; app.ready = false; }
        cancelProcessWork(app.packageCode, app.processName, app);
        // No usable bind/finishAttach will arrive. End the unbound framework
        // process instead of leaving it and its callers permanently pending.
        try { app.thread.scheduleExit(); }
        catch (RemoteException | RuntimeException unavailable) {
            SystemServer.log("unbound process exit failed: " + unavailable.getClass().getSimpleName());
        }
        if (app.spawned) Zygote.killChild(app.pid, app.nativeStartTime);
    }

    /** The process with this pid (a caller), or null. */
    ProcessRecord callerProcess(int pid) {
        synchronized (this) {
            return processByPid(pid);
        }
    }

    private void bindApplication(ProcessRecord app) {
        // DONT_KILL_APP also retains an already admitted child which has not yet
        // attached. Bind that child normally; current provider/component queries
        // exclude disabled work without leaving its application thread unbound.
        ApplicationInfo ai = mPm.getApplicationInfo(app.packageName,
                PackageManager.GET_META_DATA | PackageManager.GET_SHARED_LIBRARY_FILES
                        | PackageManager.MATCH_DISABLED_COMPONENTS, 0);
        if (ai == null || !processBindingCurrent(app)) { rejectProcessBinding(app); return; }
        ai = new ApplicationInfo(ai);
        ai.processName = app.processName;
        Configuration config = LocaleManagerService.configurationFor(app.packageName);
        synchronized (this) {
            app.config = config;
        }
        try {
            mAm.bindApplication(app, ai, config);
            SystemServer.log("bindApplication: " + app);
        } catch (Throwable e) {
            // Reported to the caller (an exception crosses binder), not fatal to the server.
            SystemServer.log("bindApplication " + app + " failed: " + e);
            e.printStackTrace();
            throw new IllegalStateException("bindApplication failed in the system server: "
                    + e, e);
        }
    }

    void processDied(ProcessRecord app) {
        List<ActivityRecord> released = new ArrayList<>();
        List<PendingWork> canceled = new ArrayList<>();
        List<ActivityResultRoute> canceledResults = new ArrayList<>();
        java.util.Set<Integer> affectedTasks = new java.util.LinkedHashSet<>();
        synchronized (this) {
            if (!mProcesses.remove(app)) return;
            app.dead = true;
            mPendingWork.removeIf(work -> {
                if (work.awaitingProcess != app) return false;
                canceled.add(work);
                return true;
            });
            retireAppWindowModeLocked(app.packageName);
            for (ActivityRecord r : new ArrayList<>(app.activities)) {
                for (ActivityRecord a : mActivities) {
                    if (a.waitingFor == r) {
                        a.waitingFor = null;
                        if (!a.finishing && a.state == State.INITIALIZING
                                && a.app != null && a.app != app && a.app.ready) released.add(a);
                    }
                }
                if (app.spawned && app.ready && !app.exiting && !r.finishing
                        && r.state == State.INITIALIZING && !r.launchScheduled) {
                    // The accepted start is still in server history, for example while
                    // it waits for the old activity's pause. Only its process is gone.
                    r.app = null;
                    r.launchGeneration = null;
                    r.deferredHistory = true;
                    affectedTasks.add(r.taskId);
                    continue;
                }
                // A launch that lost its process before drawing or becoming idle must
                // report failure, even with no saved state and removal below. A drawn
                // activity has already launched even if its looper never becomes idle.
                if (!launched(r) && !r.finishing && r.state != State.DESTROYED) r.launchFailed = true;
                recordUsage(r, ActivityUsageHistory.State.TERMINATED);
                if (r.finishing || r.state == State.DESTROYED
                        || r.savedState == null && (r.info.flags & ActivityInfo.FLAG_STATE_NOT_NEEDED) == 0) {
                    // Only a removed activity has ended; one kept with its saved state
                    // is recreated in a new process (a configuration still in progress).
                    activityEnded(r);
                    // A removed activity cannot return its result. A finishing activity
                    // already submitted its result and must keep that outcome.
                    if (!r.finishing && r.state != State.DESTROYED && r.resultTo != null) {
                        canceledResults.add(new ActivityResultRoute(r.resultTo, r.resultWho, r.requestCode));
                        r.resultTo = null;
                    }
                    r.state = State.DESTROYED;
                    accountActivityFinished(r);
                    mActivities.remove(r);
                    revokeActivityGrants(r);
                    affectedTasks.add(r.taskId);
                    if (topOf(r.taskId) == null) {
                        mTaskOrder.remove(Integer.valueOf(r.taskId));
                        mTaskRotation.delete(r.taskId);
                    }
                } else {
                    r.app = null;
                    r.launchGeneration = null;
                    r.launchScheduled = false;
                    r.state = State.STOPPED;
                    r.idle = false;
                    r.drawn = false;
                    r.stopWhenIdle = false;
                    r.waitingFor = null;
                    r.activityWindowGrant = null;
                }
            }
            app.activities.clear();
            if (mTopResumed != null && mTopResumed.app == null) mTopResumed = null;
            updateIdle();
            notifyAll();
        }
        // Make cancellations available before resuming or restoring the caller.
        for (ActivityResultRoute route : canceledResults) cancelActivityResult(route);
        updateTopResumed();
        SystemServer.log(app + " died");
        if (mAm != null) mAm.processDied(app);
        for (PendingWork work : canceled) work.canceled.run();
        for (ActivityRecord activity : released) realStartActivity(activity);
        for (int taskId : affectedTasks) realizeTaskHistory(taskId);
        if (!app.spawned) mExitStatus.unavailable(app.exitGeneration);
        if (app.spawned && app.packageName != null) {
            // Its exit code, once Windows has it (binder may tell first).
            Thread t = new Thread(() -> {
                int code = Zygote.STILL_ACTIVE;
                for (int i = 0; i < 40 && code == Zygote.STILL_ACTIVE; i++) {
                    code = Zygote.exitCode(app.pid);
                    if (code == Zygote.STILL_ACTIVE) SystemClock.sleep(250);
                }
                if (code != Zygote.STILL_ACTIVE && code != -1) {
                    boolean published;
                    synchronized (this) {
                        published = mExitStatus.exited(app.exitGeneration, app.pid, code);
                    }
                    if (published) SystemServer.log(app + " exited with code " + code);
                } else {
                    mExitStatus.unavailable(app.exitGeneration);
                }
            }, "exit-code " + app.pid);
            t.setDaemon(true);
            t.start();
        }
    }

    /** Current PID ownership, independent of lifecycle admission. Guarded by this. */
    private ProcessRecord attachedProcessByPid(int pid) {
        for (int i = mProcesses.size() - 1; i >= 0; i--) {
            ProcessRecord app = mProcesses.get(i);
            if (app.pid == pid && !app.pidSuperseded) return app;
        }
        return null;
    }

    private ProcessRecord processByPid(int pid) {
        ProcessRecord app = attachedProcessByPid(pid);
        return app != null && !app.dead && !app.exiting ? app : null;
    }

    // --- the client transactions -------------------------------------------------------

    /** Only new windows in an implicitly headless process may gain inherited graphics. */
    private String promotedActivityMode(ActivityRecord r, ProcessRecord process) {
        if (!com.gesher.app.window.WindowMode.HEADLESS.equals(process.windowMode)) return null;
        String explicit = WindowManagerService.windowMode(r.info.packageName);
        if (com.gesher.app.window.WindowMode.HEADLESS.equals(explicit)) return null;
        if (explicit != null) return explicit; // an explicit hidden mode remains hidden
        if (process.windowModeExplicit) return null;
        String inherited = com.gesher.app.window.WindowMode.parse(r.inheritedWindowMode);
        return com.gesher.app.window.WindowMode.WINDOW.equals(inherited)
                || com.gesher.app.window.WindowMode.HIDDEN.equals(inherited) ? inherited : null;
    }

    /** Private capability accompanies exactly one system-created activity launch. */
    private IBinder createActivityWindowGrant(ActivityRecord r) {
        synchronized (this) {
            if (r.app == null || r.finishing || r.state != State.INITIALIZING
                    || !mActivities.contains(r)) return null;
            String mode = promotedActivityMode(r, r.app);
            if ("1".equals(System.getenv("GESHER_TRACE_ACTIVITY_MODE"))) {
                SystemServer.log("activity-mode new-activity target-package=" + r.info.packageName
                        + " target-process=" + r.app.processName + " startup=" + r.app.windowMode
                        + " captured-explicit=" + r.app.windowModeExplicit + " explicit-target="
                        + WindowManagerService.windowMode(r.info.packageName) + " resolved=" + mode);
            }
            if (mode == null) return null;
            ProcessRecord process = r.app;
            ApkPackage code = mPm.get(r.info.packageName);
            if (code == null) return null;
            r.activityWindowMode = mode;
            Binder grant = new Binder(GesherActivityWindowModeItem.DESCRIPTOR) {
                @Override protected boolean onTransact(int transaction, Parcel data, Parcel reply,
                        int flags) throws RemoteException {
                    if (transaction != GesherActivityWindowModeItem.RESOLVE) {
                        return super.onTransact(transaction, data, reply, flags);
                    }
                    data.enforceInterface(GesherActivityWindowModeItem.DESCRIPTOR);
                    IBinder token = data.readStrongBinder(); data.enforceNoDataAvail();
                    if (Binder.getCallingPid() != process.pid || Binder.getCallingUid() != process.uid) {
                        throw new SecurityException("Activity window capability belongs to its target process");
                    }
                    String permitted = null;
                    synchronized (ActivityTaskManagerService.this) {
                        if (r.activityWindowGrant == this && r.token.equals(token) && r.app == process
                                && !r.finishing && r.state != State.DESTROYED && !process.exiting
                                && mActivities.contains(r) && mProcesses.contains(process)
                                && mPm.get(r.info.packageName) == code) {
                            permitted = promotedActivityMode(r, process);
                        }
                        r.activityWindowMode = permitted;
                    }
                    reply.writeNoException(); reply.writeString(permitted);
                    return true;
                }
            };
            r.activityWindowGrant = grant;
            return grant;
        }
    }

    /** Realize only visible history, retaining the opaque parents without starting their processes. */
    private void realizeTaskHistory(int taskId) {
        synchronized (this) {
            mHistoryToRealize.add(taskId);
            if (mRealizingHistory || mStackPublications != 0) return;
            mRealizingHistory = true;
        }
        try {
            while (true) {
                int next;
                synchronized (this) {
                    if (mHistoryToRealize.isEmpty() || mStackPublications != 0) {
                        mRealizingHistory = false;
                        return;
                    }
                    next = mHistoryToRealize.iterator().next();
                    mHistoryToRealize.remove(next);
                }
                realizeTaskHistoryOnce(next);
            }
        } catch (RuntimeException | Error failure) {
            synchronized (this) { mRealizingHistory = false; }
            throw failure;
        }
    }

    private void realizeTaskHistoryOnce(int taskId) {
        List<ActivityRecord> visible = new ArrayList<>();
        List<ActivityRecord> reconfigure = new ArrayList<>();
        synchronized (this) {
            if (mStackPublications != 0) { mHistoryToRealize.add(taskId); return; }
            if (topOf(taskId) == null) {
                discardAppTaskLocked(taskId);
                mTaskOrder.remove(Integer.valueOf(taskId));
                mHiddenTasks.remove(taskId);
                mTaskBounds.remove(taskId);
                mTaskRotation.delete(taskId);
            }
            if (mHiddenTasks.contains(taskId)) return;
            if (updateRotationLocked(taskId)) {
                for (ActivityRecord activity : mActivities) {
                    if (activity.taskId == taskId && !activity.finishing && activity.app != null
                            && activity.state != State.INITIALIZING) reconfigure.add(activity);
                }
            }
            for (int i = mActivities.size() - 1; i >= 0; i--) {
                ActivityRecord activity = mActivities.get(i);
                if (activity.taskId != taskId || activity.finishing || activity.state == State.DESTROYED) continue;
                if (activity.deferredHistory && activity.batchOwner == null) visible.add(activity);
                if (!activity.translucent) break;
            }
        }
        java.util.Collections.reverse(visible);
        for (ActivityRecord activity : visible) realizeHistory(activity);
        for (ActivityRecord activity : reconfigure) ensureConfiguration(activity);
        resumeHistoryTop(taskId);
        updateTopResumed();
    }

    /** A reused/reordered live top follows the same pause handoff as a new instance. */
    private void resumeHistoryTop(int taskId) {
        ActivityRecord resume = null, pause = null;
        synchronized (this) {
            if (mStackPublications != 0 || mHiddenTasks.contains(taskId)) return;
            ActivityRecord top = topOf(taskId);
            if (top == null || top.app == null || !top.app.ready || !activityCodeCurrent(top)) return;
            if (top.state != State.PAUSED && top.state != State.STARTED
                    && top.state != State.STOPPED && top.state != State.STOPPING) return;
            ActivityRecord previous = front(top);
            if (previous == null) resume = top;
            else {
                top.waitingFor = previous;
                top.resumeAfterPause = true;
                if (previous.state != State.PAUSING) pause = previous;
            }
        }
        if (pause != null) pause(pause, false);
        if (resume != null) resume(resume);
    }

    private void realizeHistory(ActivityRecord r) {
        boolean current;
        synchronized (this) {
            current = activityCodeCurrent(r)
                    && (r.sourceLifetime == null || r.sourceLifetime.getAsBoolean());
        }
        if (!current) {
            finish(r, "history-target-unavailable", android.app.Activity.RESULT_CANCELED, null);
            return;
        }
        ProcessRecord bind = null;
        ActivityRecord pause = null;
        boolean needProcess = false, launchNow = false;
        synchronized (this) {
            if (!mActivities.contains(r) || r.finishing || r.state != State.INITIALIZING
                    || !r.deferredHistory || r.batchOwner != null || mStackPublications != 0 || !isVisible(r)) return;
            r.deferredHistory = false;
            ProcessRecord app = r.app;
            if (app == null) app = processFor(r.info.packageName,
                    componentProcess(r.info.packageName, r.info.processName));
            if (app == null && r.historyEntry) {
                app = unassignedProcess(r.launchedFromPid);
                if (app != null) {
                    assignPackage(app, r.info.packageName,
                            componentProcess(r.info.packageName, r.info.processName));
                    bind = app;
                }
            }
            if (app != null) {
                if (r.app == null) attach(r, app);
            } else {
                needProcess = true;
                for (PendingProcess pending : mStarting.values()) {
                    if (pending.packageName.equals(r.info.packageName)
                            && pending.processName.equals(componentProcess(r.info.packageName, r.info.processName))) {
                        r.launchGeneration = pending.exitGeneration;
                        break;
                    }
                }
            }
            // A previously running foreground activity must acknowledge its pause.
            // Uninstantiated parent history has no lifecycle to wait for.
            ActivityRecord front = topOf(r.taskId) == r ? front(r) : null;
            if (front != null) {
                r.waitingFor = front;
                if (front.state != State.PAUSING) pause = front;
            }
            launchNow = r.waitingFor == null && app != null && app.ready;
        }
        if (bind != null) bindApplication(bind);
        if (needProcess) startProcess(r.info.packageName,
                componentProcess(r.info.packageName, r.info.processName), "activity " + r.name(),
                r.inheritedWindowMode);
        if (pause != null) pause(pause, false);
        if (launchNow) realStartActivity(r);
    }

    /** ActivityTaskSupervisor.realStartActivityLocked: create in the required visible state. */
    private void realStartActivity(ActivityRecord r) {
        if (activityCodeCurrent(r) && !r.targetCode.componentEnabled(r.info.name, ApkPackage.ComponentKind.ACTIVITY)) {
            finishDisabledActivity(r); return;
        }
        ProcessRecord launchProcess;
        synchronized (this) {
            if (r.state != State.INITIALIZING || r.launchScheduled || r.launchDispatching
                    || r.finishing || r.deferredHistory
                    || r.waitingFor != null || r.app == null || !r.app.ready || r.nativeUiCount > 0) return;
            if (r.resumeDispatching) return;
            if (r.app.exiting || r.app.dead
                    || r.app.enabledProcessLifetime != null && !r.app.enabledProcessLifetime.getAsBoolean()) return;
            // ActivityTaskSupervisor: only the top and the activities ensureActivitiesVisible
            // shows are started. One that another activity was started in front of while
            // both waited for the same pause (a launcher start and the app's own next
            // screen) waits, as a history entry does, until it is revealed.
            if ((r.historyEntry || topOf(r.taskId) != r) && !isVisible(r)) {
                r.deferredHistory = true;
                return;
            }
            boolean current = mActivities.contains(r) && r.state != State.DESTROYED && activityCodeCurrent(r)
                    && !mPm.permissions().isReviewRequired(r.targetCode)
                    && (r.sourceLifetime == null || r.sourceLifetime.getAsBoolean());
            launchProcess = current ? r.app : null;
            if (current) r.launchScheduled = true;
        }
        if (launchProcess == null) {
            mExitStatus.unavailable(r.launchGeneration); r.finishing = true; remove(r); return;
        }
        Configuration config = LocaleManagerService.configurationFor(r.info.packageName);
        Rect task;
        int rotation;
        List<ResultInfo> results;
        List<ReferrerIntent> newIntents;
        boolean andResume;
        ClientTransaction t = new ClientTransaction(launchProcess.thread);
        synchronized (this) {
            // Process death can release the reservation while configuration is prepared.
            if (r.app != launchProcess || r.state != State.INITIALIZING || r.finishing
                    || launchProcess.dead || launchProcess.exiting) return;
            task = taskBoundsLocked(r.taskId);
            rotation = mTaskRotation.get(r.taskId, Surface.ROTATION_0);
            r.config = effectiveConfiguration(config, task, rotation);
            r.configPending = false;
            // A sized or rotated task overrides the display configuration.
            Configuration override = taskOverride(task, rotation, config);
            results = takeResults(r);
            newIntents = r.pendingNewIntents.isEmpty() ? null : new ArrayList<>(r.pendingNewIntents);
            r.pendingNewIntents.clear();
            // ActivityTaskSupervisor.realStartActivityLocked(andResume = isTop): one shown
            // under a translucent top is created paused.
            andResume = !exactAlarmSettingsCoversTask(r.taskId) && r.chooserCoverCount == 0
                    && r.nativeUiCount == 0 && topOf(r.taskId) == r;
            IBinder windowGrant = createActivityWindowGrant(r);
            if (windowGrant != null) {
                t.addTransactionItem(new GesherActivityWindowModeItem(r.token, windowGrant));
            }
            t.addTransactionItem(new LaunchActivityItem(r.token, r.intent,
                    System.identityHashCode(r), r.info, config, override,
                    Context.DEVICE_ID_DEFAULT, r.launchedFromPackage, null /* voiceInteractor */,
                    ActivityManager.PROCESS_STATE_TOP, r.savedState, r.persistentState, results, newIntents,
                    null /* sceneTransitionInfo */, true /* isForward */, null /* profilerInfo */,
                    new Binder() /* assistToken */, mClient.asInterface(),
                    new Binder() /* shareableActivityToken */, false /* launchedFromBubble */,
                    null /* taskFragmentToken */, r.initialCallerInfoAccessToken,
                    windowInfo(task), Display.DEFAULT_DISPLAY));
            if (andResume) {
                t.addTransactionItem(new ResumeActivityItem(r.token, true /* isForward */,
                        false /* shouldSendCompatFakeFocus */));
            } else {
                t.addTransactionItem(new PauseActivityItem(r.token, false, false, false, false));
            }
            r.launchDispatching = true;
            r.launchingPaused = !andResume;
            setState(r, State.LAUNCHING);
            if (shortcutProcessCurrent(launchProcess)) launchProcess.shortcutHasShownUi = true;
        }
        if (rotation != Surface.ROTATION_0) {
            SystemServer.log(r.name() + " launches in task " + r.taskId + " turned to "
                    + TaskConfiguration.rotationName(rotation) + " (" + task.width() + "x"
                    + task.height() + ")");
        }
        String what = andResume ? "LaunchActivityItem, ResumeActivityItem"
                : "LaunchActivityItem, PauseActivityItem";
        boolean accepted = false;
        try {
            accepted = schedule(launchProcess, r, t, what);
        } finally {
            boolean retry;
            synchronized (this) {
                if (!accepted && !isActivityRetired(r) && !r.finishing) {
                    // Older deliveries precede anything queued while the process was dying.
                    if (results != null) r.pendingResults.addAll(0, results);
                    if (newIntents != null) r.pendingNewIntents.addAll(0, newIntents);
                }
                r.launchDispatching = false;
                retry = r.app != launchProcess && r.app != null && r.state == State.INITIALIZING;
            }
            if (retry) realStartActivity(r);
        }
    }

    /** The ActivityWindowInfo of an activity in a task of {@code task} bounds (null: display). */
    private static ActivityWindowInfo windowInfo(Rect task) {
        Rect bounds = task != null ? new Rect(task)
                : new Rect(0, 0, DeviceProfile.WIDTH, DeviceProfile.HEIGHT);
        ActivityWindowInfo info = new ActivityWindowInfo();
        info.set(false /* isEmbedded */, bounds, bounds);
        return info;
    }

    /** The last sequence number given to an activity's override configuration. */
    private int mConfigSeq;
    private long mDisplaySeq;

    /**
     * The override of a task {@code task} in size (null: the display's): its size
     * configuration (TaskConfiguration), with a sequence number newer than every one given
     * before and than the package's configuration {@code global}'s: the client drops an
     * override that is not newer than the one it has (a seq of 0 too), and a task's size
     * changes back and forth with the same package configuration.
     */
    private synchronized Configuration taskOverride(Rect task, int rotation,
            Configuration global) {
        Configuration override = TaskConfiguration.override(
                task != null ? task : TaskConfiguration.display(rotation), rotation);
        mConfigSeq = Math.max(mConfigSeq, global.seq) + 1;
        if (mConfigSeq == 0) mConfigSeq = 1;
        override.seq = mConfigSeq;
        // A shared process may host an activity with another package's night override.
        // ActivityConfigurationChangeItem carries only the activity override, so it
        // must retain that package's mode independently of the process configuration.
        override.uiMode = global.uiMode;
        return override;
    }

    /** What an activity sees: its package's configuration with its task's override. */
    private static Configuration effectiveConfiguration(Configuration global, Rect task,
            int rotation) {
        Configuration c = new Configuration(global);
        c.updateFrom(TaskConfiguration.override(
                task != null ? task : TaskConfiguration.display(rotation), rotation));
        return c;
    }

    /**
     * The task's bounds: the size the user gave its window, else the display turned to the
     * task's rotation; null for the display as it is. Guarded by this.
     */
    private Rect taskBoundsLocked(int taskId) {
        Rect user = mTaskBounds.get(taskId);
        if (user != null) return user;
        int rotation = mTaskRotation.get(taskId, Surface.ROTATION_0);
        return rotation == Surface.ROTATION_0 ? null : TaskConfiguration.display(rotation);
    }

    /**
     * DisplayRotation.updateOrientation for a task (windows3 track): the orientation its top
     * activity asks for (one asking for {@code behind}, and a translucent one asking for
     * nothing, leave it to the one below, as TaskFragment.getOrientation does) turns the
     * task's display (TaskConfiguration.rotationFor). Returns whether the rotation changed.
     * Guarded by this.
     */
    private boolean updateRotationLocked(int taskId) {
        int requested = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
        for (int i = mActivities.size() - 1; i >= 0; i--) {
            ActivityRecord a = mActivities.get(i);
            if (a.taskId != taskId || a.finishing || a.state == State.DESTROYED) continue;
            int o = a.requestedOrientation;
            if (o == ActivityInfo.SCREEN_ORIENTATION_BEHIND) continue;
            if (o == ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED && a.translucent) continue;
            requested = o;
            break;
        }
        int current = mTaskRotation.get(taskId, Surface.ROTATION_0);
        int rotation = TaskConfiguration.rotationFor(requested, current);
        if (rotation == current) return false;
        // The window turns to the display's new size: the size the user gave it goes.
        mTaskBounds.remove(taskId);
        if (rotation == Surface.ROTATION_0) {
            mTaskRotation.delete(taskId);
        } else {
            mTaskRotation.put(taskId, rotation);
        }
        SystemServer.log("task " + taskId + " turned from " + TaskConfiguration.rotationName(current)
                + " to " + TaskConfiguration.rotationName(rotation) + " for orientation "
                + ActivityInfo.screenOrientationToString(requested));
        return true;
    }

    /**
     * ActivityClientController.setRequestedOrientation (Activity.setRequestedOrientation): the
     * activity's orientation request; when it turns its task's display, the task's activities
     * get the configuration (told, or relaunched: now if resumed, else when they are).
     */
    void setRequestedOrientation(ActivityRecord r, int orientation) {
        List<ActivityRecord> reconfigure = new ArrayList<>();
        synchronized (this) {
            if (r.requestedOrientation == orientation) return;
            r.requestedOrientation = orientation;
            if (!updateRotationLocked(r.taskId)) {
                SystemServer.log(r.name() + " asks for orientation "
                        + ActivityInfo.screenOrientationToString(orientation)
                        + ": task " + r.taskId + " stays as it is");
                return;
            }
            for (ActivityRecord a : mActivities) {
                if (a.taskId == r.taskId && !a.finishing && a.app != null) reconfigure.add(a);
            }
        }
        for (ActivityRecord a : reconfigure) ensureConfiguration(a);
        updateTopResumed();
    }

    /** ActivityClientController.getRequestedOrientation. */
    synchronized int getRequestedOrientation(ActivityRecord r) {
        return r.requestedOrientation;
    }

    // --- multi-resume (windows3 track) ------------------------------------------------------

    /** The task came to the front (started in, moved to the front). Guarded by this. */
    private void focusTaskLocked(int taskId) {
        mTaskOrder.remove(Integer.valueOf(taskId));
        mTaskOrder.add(taskId);
        AppTaskRecord task = mAppTasks.get(taskId);
        if (task != null) {
            task.lastActiveTime = SystemClock.elapsedRealtime();
            notifyTaskStackChangedLocked();
        }
        coverAppTasksLocked(taskId);
    }

    // --- one window per app (ADR 0088) -------------------------------------------------------

    /** The package whose window a task is shown in (its owner, getAppTasks'), or null. */
    private String appOfLocked(int taskId) {
        AppTaskRecord task = mAppTasks.get(taskId);
        return task != null ? task.owner.packageName : null;
    }

    /**
     * The task came to the front: unless its package's tasks are windows of their own, or
     * its top activity is translucent or floating (what is under it stays visible), the
     * package's other visible tasks go to the back, as the task in front covers them on a
     * phone. Their activities are paused and stopped by updateTopResumed. Guarded by this.
     */
    private void coverAppTasksLocked(int taskId) {
        mAppHiddenTasks.remove(taskId);
        String app = appOfLocked(taskId);
        if (app == null || com.gesher.app.window.AppWindows.separate(app)) return;
        ActivityRecord top = topOf(taskId);
        if (top == null || top.translucent) return;
        Integer previous = mAppFront.put(app, taskId);
        if (previous == null || previous != taskId) {
            mAppFrontSince.put(app, SystemClock.uptimeMillis());
        }
        for (int other : mTaskOrder) {
            if (other == taskId || mHiddenTasks.contains(other) || topOf(other) == null
                    || !app.equals(appOfLocked(other))) continue;
            mHiddenTasks.add(other);
            mAppHiddenTasks.add(other);
            mAppHidePending.add(other);
            notifyTaskStackChangedLocked();
        }
    }

    /**
     * Whether a task its app's window covered a moment ago is asked to the front (guarded by
     * this): the late activation of its window, not the user's choice (APP_FRONT_SETTLE_MS).
     */
    private boolean settlingAppTaskLocked(int taskId) {
        if (!mAppHiddenTasks.contains(taskId)) return false;
        String app = appOfLocked(taskId);
        Long since = app != null ? mAppFrontSince.get(app) : null;
        Integer front = app != null ? mAppFront.get(app) : null;
        return since != null && front != null && front != taskId && topOf(front) != null
                && SystemClock.uptimeMillis() - since < APP_FRONT_SETTLE_MS;
    }

    /**
     * Tasks to bring back (guarded by this): for each app whose task in front has no
     * activity left (finished, Back on its root), the latest task the app's window hid,
     * unless the user had minimized the one in front.
     */
    private List<Integer> uncoverAppTasksLocked() {
        List<Integer> restore = new ArrayList<>();
        for (java.util.Iterator<Map.Entry<String, Integer>> it = mAppFront.entrySet().iterator();
                it.hasNext(); ) {
            Map.Entry<String, Integer> entry = it.next();
            int front = entry.getValue();
            if (topOf(front) != null) continue;
            it.remove();
            mAppFrontSince.remove(entry.getKey());
            if (mHiddenTasks.contains(front) && !mAppHiddenTasks.contains(front)) continue;
            for (int i = mTaskOrder.size() - 1; i >= 0; i--) {
                int task = mTaskOrder.get(i);
                if (task != front && mAppHiddenTasks.contains(task) && topOf(task) != null
                        && entry.getKey().equals(appOfLocked(task))) {
                    restore.add(task);
                    break;
                }
            }
        }
        return restore;
    }

    /**
     * Pauses and stops the activities of the tasks coverAppTasksLocked moved to the back, and
     * brings back what uncoverAppTasksLocked finds (after updateTopResumed).
     */
    private void applyAppWindows() {
        List<Integer> hide;
        List<Integer> restore;
        synchronized (this) {
            hide = new ArrayList<>(mAppHidePending);
            mAppHidePending.clear();
            restore = uncoverAppTasksLocked();
        }
        for (int taskId : hide) {
            SystemServer.log("task " + taskId + " is covered by another task of its app"
                    + " (one window per app)");
            stopHiddenTask(taskId);
        }
        for (int taskId : restore) {
            SystemServer.log("task " + taskId + " comes back in its app's window");
            moveTaskToFront(taskId, null);
        }
    }

    private void recordAppTaskLocked(ActivityRecord activity, boolean clearTask) {
        AppTaskRecord task = mAppTasks.get(activity.taskId);
        if (task == null || clearTask && task.owner != activity.targetCode) {
            mAppTasks.put(activity.taskId, new AppTaskRecord(activity));
        } else if (clearTask) {
            task.updateBase(activity);
        }
    }

    private void discardAppTaskLocked(int taskId) {
        mAppHiddenTasks.remove(taskId);
        if (mAppTasks.remove(taskId) != null) notifyTaskStackChangedLocked();
    }

    /**
     * The activity that should be the top resumed one (ActivityTaskSupervisor's
     * mTopResumedActivity): the top of the task that came to the front last and is not at the
     * back, if it is in a process. Guarded by this.
     */
    private ActivityRecord topResumedCandidateLocked() {
        ActivityRecord top = focusedTaskTopLocked();
        return top != null && top.app != null && !exactAlarmSettingsCoversTask(top.taskId)
                && top.nativeUiCount == 0 && top.chooserCoverCount == 0 ? top : null;
    }

    /** The focused task remains the target of detached native UI while covered. Guarded by this. */
    private ActivityRecord focusedTaskTopLocked() {
        for (int i = mTaskOrder.size() - 1; i >= 0; i--) {
            int taskId = mTaskOrder.get(i);
            if (mHiddenTasks.contains(taskId)) continue;
            ActivityRecord top = topOf(taskId);
            if (top == null) continue;
            return top;
        }
        return null;
    }

    /**
     * ActivityTaskSupervisor.updateTopResumedActivityIfNeeded: the activity that was the top
     * resumed one is told it no longer is (TopResumedActivityChangeItem false), the new one
     * that it is, once it is resumed (the app reports onTopResumedActivityChanged when it
     * resumes, and false again whenever it pauses). Other visible tasks' top activities stay
     * resumed (multi-resume).
     */
    private void updateTopResumed() {
        noteShortcutForeground(null, 0);
        if (mAm != null) mPm.appOps().requestUidStateRefresh();
        ActivityRecord lose = null;
        ActivityRecord gain = null;
        int displayRotation;
        long displaySequence;
        boolean topPackageChanged;
        synchronized (this) {
            ActivityRecord want = topResumedCandidateLocked();
            displayRotation = want == null ? Surface.ROTATION_0
                    : mTaskRotation.get(want.taskId, Surface.ROTATION_0);
            displaySequence = ++mDisplaySeq;
            if (mTopResumed != null && mTopResumed != want) {
                if (mTopResumed.topSent && mTopResumed.app != null
                        && mTopResumed.state != State.DESTROYED) {
                    lose = mTopResumed;
                }
                mTopResumed.topSent = false;
            }
            mTopResumed = want;
            String topPackage = topResumedPackage();
            topPackageChanged = !java.util.Objects.equals(mLastTopResumedPackage, topPackage);
            mLastTopResumedPackage = topPackage;
            if (want != null && !want.topSent && want.state == State.RESUMED) {
                want.topSent = true;
                gain = want;
            }
        }
        Runnable listener = mTopResumedPackageListener;
        if (topPackageChanged && listener != null) listener.run();
        com.gesher.app.window.ApplicationDisplay.update(displayRotation, displaySequence);
        if (lose != null) {
            ClientTransaction t = new ClientTransaction(lose.app.thread);
            t.addTransactionItem(new TopResumedActivityChangeItem(lose.token, false));
            schedule(lose, t, "TopResumedActivityChangeItem (no longer the top resumed activity)");
        }
        if (gain != null) {
            ClientTransaction t = new ClientTransaction(gain.app.thread);
            t.addTransactionItem(new TopResumedActivityChangeItem(gain.token, true));
            schedule(gain, t, "TopResumedActivityChangeItem (the top resumed activity)");
        }
        // Tasks came to the front or went (ADR 0088): their app's other tasks stop or return.
        applyAppWindows();
    }

    /**
     * IActivityTaskManager.resizeTask (the user resized the task's window: its window
     * session tells): the task's configuration is that of its size (TaskConfiguration) over
     * its package's. Each of its activities gets it as for any configuration change
     * ({@link #ensureConfiguration}: told if it handles the changes, else relaunched; now if
     * it is resumed, else when it is). The changes it handles also reach it through its
     * window (ViewRootImpl's activity config callback).
     */
    @Override
    public void resizeTask(int taskId, Rect bounds, int resizeMode) {
        List<ActivityRecord> activities = new ArrayList<>();
        Rect task;
        synchronized (this) {
            // The display's size (turned as the task is) is no size of the user's.
            Rect display = TaskConfiguration.display(mTaskRotation.get(taskId, Surface.ROTATION_0));
            task = bounds == null || bounds.isEmpty()
                    || (bounds.width() == display.width() && bounds.height() == display.height())
                    ? null : new Rect(0, 0, bounds.width(), bounds.height());
            Rect old = mTaskBounds.get(taskId);
            if (old == null ? task == null : old.equals(task)) return;
            if (task != null) {
                mTaskBounds.put(taskId, task);
            } else {
                mTaskBounds.remove(taskId);
            }
            for (ActivityRecord a : mActivities) {
                if (a.taskId == taskId && !a.finishing && a.app != null) activities.add(a);
            }
        }
        SystemServer.log("task " + taskId + " resized to "
                + (task != null ? task.width() + "x" + task.height() : "the display"));
        for (ActivityRecord a : activities) ensureConfiguration(a);
    }

    /** reportSizeConfigurations: the size buckets the activity's resources care about. */
    void reportSizeConfigurations(ActivityRecord r,
            android.window.SizeConfigurationBuckets buckets) {
        synchronized (this) {
            r.sizeBuckets = buckets;
        }
    }

    private List<ResultInfo> takeResults(ActivityRecord r) {
        synchronized (this) {
            if (r.pendingResults.isEmpty()) return null;
            List<ResultInfo> results = new ArrayList<>(r.pendingResults);
            r.pendingResults.clear();
            return results;
        }
    }

    /**
     * Resumes an activity that was paused or stopped, with the results waiting for it
     * (ActivityResultItem, delivered before onResume), as TaskFragment.resumeTopActivity.
     */
    private void resume(ActivityRecord r) {
        if (!activityEnabled(r)) { finishDisabledActivity(r); return; }
        final ProcessRecord app;
        final State previousState;
        final boolean previousStopWhenIdle, previousIdle, previousConfigPending;
        final Configuration previousConfig;
        final List<ResultInfo> results;
        synchronized (this) {
            if (!mActivities.contains(r) || r.finishing || r.app == null || !r.app.ready
                    || r.resumeDispatching || r.nativeUiCount > 0
                    || r.app.exiting || r.app.dead
                    || r.app.enabledProcessLifetime != null && !r.app.enabledProcessLifetime.getAsBoolean()
                    || !activityCodeCurrent(r) || r.waitingFor != null
                    || exactAlarmSettingsCoversTask(r.taskId) || r.chooserCoverCount > 0
                    || mHiddenTasks.contains(r.taskId) || topOf(r.taskId) != r
                    || (r.state != State.PAUSED && r.state != State.STARTED
                        && r.state != State.STOPPING && r.state != State.STOPPED)) return;
            app = r.app;
            previousState = r.state;
            previousStopWhenIdle = r.stopWhenIdle;
            previousIdle = r.idle;
            previousConfig = r.config;
            previousConfigPending = r.configPending;
            results = takeResults(r);
            r.resumeDispatching = true;
            r.state = State.RESUMING;
            r.stopWhenIdle = false;
            r.idle = false;
            notifyAll();
        }
        boolean accepted = false;
        try {
            Configuration global = LocaleManagerService.configurationFor(r.info.packageName);
            ClientTransaction t = new ClientTransaction(app.thread);
            String what;
            synchronized (this) {
                if (r.app != app || app.exiting || app.dead || r.finishing
                        || r.state != State.RESUMING || isActivityRetired(r)) return;
                // Apply changes made while it was covered, with results in the
                // relaunch transaction when the Activity must be recreated.
                String config = configurationItem(r, t, results, global);
                boolean relaunch = config != null && config.startsWith("ActivityRelaunchItem");
                if (results != null && !relaunch) {
                    t.addTransactionItem(new ActivityResultItem(r.token, results));
                }
                t.addTransactionItem(new ResumeActivityItem(r.token, false /* isForward */,
                        false /* shouldSendCompatFakeFocus */));
                what = (config != null ? config + ", " : "")
                        + (results != null && !relaunch ? "ActivityResultItem, " : "")
                        + "ResumeActivityItem";
            }
            accepted = schedule(app, r, t, what);
        } finally {
            boolean launchReplacement;
            synchronized (this) {
                if (!accepted && !isActivityRetired(r) && !r.finishing) {
                    // A failed IPC must not consume the results. Older results
                    // precede any that arrived while the app was disconnecting.
                    if (results != null) r.pendingResults.addAll(0, results);
                    if (r.app == app && r.state == State.RESUMING) {
                        r.state = previousState;
                        r.stopWhenIdle = previousStopWhenIdle;
                        r.idle = previousIdle;
                        r.config = previousConfig;
                        r.configPending |= previousConfigPending;
                        notifyAll();
                    }
                }
                r.resumeDispatching = false;
                launchReplacement = r.app != app && r.app != null && r.state == State.INITIALIZING;
            }
            if (launchReplacement) realStartActivity(r);
        }
    }

    /** ActivityRecord.deliverNewIntentLocked: onNewIntent, around a pause if resumed. */
    private boolean activityCodeCurrent(ActivityRecord r) {
        return r.targetCode != null && mPm.get(r.info.packageName) == r.targetCode
                && !mPm.isRemovalPending(r.info.packageName);
    }

    private boolean activityEnabled(ActivityRecord r) {
        return activityCodeCurrent(r) && r.targetCode.componentEnabled(r.info.name, ApkPackage.ComponentKind.ACTIVITY);
    }

    private void deliverNewIntent(ActivityRecord r, Intent intent, String referrer,
            java.util.function.BooleanSupplier sourceCurrent, ActivityCallerState.Snapshot snapshot) {
        boolean resumed;
        IBinder callerToken = new Binder("New intent caller");
        synchronized (this) {
            if (!mActivities.contains(r) || r.finishing || r.state == State.DESTROYED
                    || !activityEnabled(r) || !sourceCurrent.getAsBoolean()) return;
            r.callerState.add(callerToken, snapshot);
            if (r.app == null || r.state == State.INITIALIZING && !r.launchScheduled) {
                r.pendingNewIntents.add(new ReferrerIntent(new Intent(intent), referrer, callerToken));
                return;
            }
            resumed = r.state == State.RESUMED || r.state == State.LAUNCHING
                    || r.state == State.RESUMING;
        }
        List<ReferrerIntent> intents = new ArrayList<>();
        intents.add(new ReferrerIntent(intent, referrer, callerToken));
        ClientTransaction t = new ClientTransaction(r.app.thread);
        t.addTransactionItem(new NewIntentItem(r.token, intents, resumed));
        schedule(r, t, "NewIntentItem");
    }

    private void deliverResult(ActivityRecord r, String resultWho, int requestCode,
            int resultCode, Intent resultData) {
        deliverResult(r, resultWho, requestCode, resultCode, resultData, null);
    }

    private void deliverResult(ActivityRecord r, String resultWho, int requestCode,
            int resultCode, Intent resultData, ProcessRecord expectedProcess) {
        if (r == null) return;
        // These results come from server-owned UI flows. Attribute them to the server
        // even when completion runs on a worker with no original Binder caller.
        final ActivityCallerState.Snapshot snapshot;
        synchronized (mPm) {
            snapshot = ActivityCallerState.capture(new ActivityCallerState.Origin(null,
                    android.os.Process.myUid(), "android", true, false), resultData, mAm.uriGrants());
        }
        IBinder callerToken = new Binder("Server activity result caller");
        ResultInfo info = new ResultInfo(resultWho, requestCode, resultCode, resultData, callerToken);
        deliverResult(r, info, callerToken, snapshot, expectedProcess);
    }

    /** Launch cancellation has no activity caller token; server UI results retain theirs. */
    private void deliverResult(ActivityRecord r, ResultInfo info, IBinder callerToken,
            ActivityCallerState.Snapshot snapshot, ProcessRecord expectedProcess) {
        boolean resumed;
        final ProcessRecord recipient;
        final IApplicationThread recipientThread;
        synchronized (this) {
            if (!mActivities.contains(r) || r.finishing || r.state == State.DESTROYED
                    || !activityCodeCurrent(r)) return;
            if (expectedProcess != null && (r.app != expectedProcess
                    || processByPid(expectedProcess.pid) != expectedProcess)) return;
            if (callerToken != null) r.callerState.add(callerToken, snapshot);
            resumed = (r.state == State.RESUMED || r.state == State.LAUNCHING || r.state == State.RESUMING);
            if (!resumed || r.app == null || r.app.thread == null) {
                r.pendingResults.add(info);
                return;
            }
            recipient = r.app;
            recipientThread = recipient == null ? null : recipient.thread;
        }
        if (recipientThread != null) {
            List<ResultInfo> list = new ArrayList<>();
            list.add(info);
            ClientTransaction t = new ClientTransaction(recipientThread);
            t.addTransactionItem(new ActivityResultItem(r.token, list));
            // A reattachment after admission must not redirect an old process's
            // cancellation to its replacement through schedule()'s mutable r.app.
            SystemServer.log("scheduleTransaction ActivityResultItem to " + r.name() + " in " + recipient);
            try {
                recipientThread.scheduleTransaction(t);
            } catch (RemoteException e) {
                SystemServer.log("scheduleTransaction to " + recipient + " failed: " + e);
                synchronized (this) {
                    // AOSP retains a result when the attached recipient could not
                    // accept it. A saved activity may already be waiting for a
                    // replacement process, but a retired record must not revive.
                    if (mActivities.contains(r) && !r.finishing && r.state != State.DESTROYED
                            && activityCodeCurrent(r)
                            && (expectedProcess == null || r.app == expectedProcess
                                && processByPid(expectedProcess.pid) == expectedProcess)) {
                        r.pendingResults.add(info);
                    }
                }
            }
        }
    }

    /** Pauses an activity (PauseActivityItem): finishing, or for another in front. */
    private void pause(ActivityRecord r, boolean finishing) {
        pause(r, finishing, !finishing);
    }

    private void pause(ActivityRecord r, boolean finishing, boolean userLeaving) {
        synchronized (this) {
            if (!finishing) r.stopWhenIdle = true;
        }
        if (r.app == null || r.app.thread == null) return;
        setState(r, State.PAUSING);
        ClientTransaction t = new ClientTransaction(r.app.thread);
        t.addTransactionItem(new PauseActivityItem(r.token, finishing /* finished */,
                userLeaving, false /* dontReport */,
                false /* autoEnteringPip */));
        schedule(r, t, "PauseActivityItem");
    }

    /** Convert microG's legacy result envelope for the framework-aware recipient. */
    private static Intent normalizeMicrogCredentialResult(String sourcePackage, String sourceActivity,
            String recipientActivity, int resultCode, Intent data) {
        // microG's compatibility producer uses the AndroidX Bundle wire format.
        // Modern AndroidX clients on our API level read the framework Parcelable.
        // Preserve the provider's actual opaque data; never synthesize credentials.
        if (resultCode != android.app.Activity.RESULT_OK || data == null
                || !"com.google.android.gms".equals(sourcePackage)
                || !"org.microg.gms.auth.credentials.identity.IdentityCredentialChooserActivity".equals(sourceActivity)
                || !"androidx.credentials.playservices.controllers.identityauth.HiddenActivity".equals(recipientActivity)) return data;
        final String key = "android.service.credentials.extra.GET_CREDENTIAL_RESPONSE";
        try {
            Bundle extras = data.getExtras();
            Object value = extras == null ? null : extras.get(key);
            if (!(value instanceof Bundle)) return data;
            Bundle legacy = (Bundle) value;
            String type = legacy.getString("androidx.credentials.provider.extra.EXTRA_CREDENTIAL_TYPE");
            Bundle content = legacy.getBundle("androidx.credentials.provider.extra.EXTRA_CREDENTIAL_DATA");
            if (type == null || type.isEmpty() || content == null) return data;
            Bundle converted = new Bundle(content);
            if ("com.google.android.libraries.identity.googleid.TYPE_GOOGLE_ID_TOKEN_CREDENTIAL".equals(type)) {
                // This microG producer also serializes the optional picture Uri
                // as a String. The current googleid consumer reads a Parcelable.
                String pictureKey = "com.google.android.libraries.identity.googleid.BUNDLE_KEY_PROFILE_PICTURE_URI";
                Object picture = converted.get(pictureKey);
                if (picture instanceof String) converted.putParcelable(pictureKey, android.net.Uri.parse((String) picture));
            }
            Intent normalized = new Intent(data);
            normalized.putExtra(key, new android.credentials.GetCredentialResponse(
                    new android.credentials.Credential(type, converted)));
            return normalized;
        } catch (RuntimeException malformed) { return data; }
    }

    /**
     * ActivityRecord.finishIfPossible: a result for the activity that asked for one, then
     * pause, stop and destroy.
     */
    boolean finish(ActivityRecord r, String reason, int resultCode, Intent resultData) {
        return finish(r, reason, resultCode, resultData, false);
    }

    boolean finishFromApp(ActivityRecord r, int resultCode, Intent resultData) {
        synchronized (this) {
            if (r.finishing) return !isActivityRetired(r);
        }
        return finish(r, "app-request", resultCode, resultData, true);
    }

    boolean finishFromApp(ActivityRecord r, int resultCode, Intent resultData, int finishTask) {
        List<ActivityRecord> task = new ArrayList<>();
        Intent removedBase = null;
        synchronized (this) {
            if (isActivityRetired(r)) return false;
            // Public Activity.finishAndRemoveTask uses WITH_ROOT_ACTIVITY (1).
            // WITH_ACTIVITY (2) removes the task even from a non-root activity.
            boolean wholeTask = finishTask == android.app.Activity.FINISH_TASK_WITH_ACTIVITY
                    || finishTask == android.app.Activity.FINISH_TASK_WITH_ROOT_ACTIVITY
                            && isTaskRoot(r);
            if (wholeTask) {
                boolean live = false;
                for (int i = mActivities.size() - 1; i >= 0; i--) {
                    ActivityRecord candidate = mActivities.get(i);
                    if (candidate.taskId == r.taskId) {
                        task.add(candidate);
                        live |= !candidate.finishing;
                    }
                }
                // A task already being removed (a second X, finishAndRemoveTask after
                // Back) is not removed again: its services were told once.
                if (live) removedBase = removedTaskBaseLocked(r.taskId);
            }
        }
        if (task.isEmpty()) return finishFromApp(r, resultCode, resultData);
        // AOSP task removal ignores the caller's success result/data and
        // cancels outstanding results while removing its activities.
        boolean removed = finishTogether(r, task, "finish-task", android.app.Activity.RESULT_CANCELED, null);
        // Activity.finishAndRemoveTask (the window's X) removes the task, as
        // ActivityClientController's removeTask does.
        if (removed) cleanUpServicesForRemovedTask(removedBase);
        return removed;
    }

    boolean finishAffinity(ActivityRecord r) {
        List<ActivityRecord> matching = new ArrayList<>();
        synchronized (this) {
            if (isActivityRetired(r)) return false;
            String affinity = r.info.taskAffinity;
            int uid = r.info.applicationInfo.uid;
            for (int i = mActivities.indexOf(r); i >= 0; i--) {
                ActivityRecord candidate = mActivities.get(i);
                if (candidate.taskId != r.taskId || candidate.state == State.DESTROYED) continue;
                // AOSP qualifies non-null affinities with their owning UID.
                if (!java.util.Objects.equals(candidate.info.taskAffinity, affinity)
                        || affinity != null && candidate.info.applicationInfo.uid != uid) {
                    break;
                }
                matching.add(candidate);
            }
        }
        return finishTogether(r, matching, "request-affinity", android.app.Activity.RESULT_CANCELED, null);
    }

    void finishSubActivities(ActivityRecord parent, String resultWho, int requestCode) {
        List<ActivityRecord> matching = new ArrayList<>();
        synchronized (this) {
            if (isActivityRetired(parent)) return;
            for (int i = mActivities.size() - 1; i >= 0; i--) {
                ActivityRecord candidate = mActivities.get(i);
                if (candidate.resultTo == parent && candidate.requestCode == requestCode
                        && java.util.Objects.equals(candidate.resultWho, resultWho)) matching.add(candidate);
            }
        }
        finishTogether(parent, matching, "request-sub", android.app.Activity.RESULT_CANCELED, null);
    }

    /** State captured before any lifecycle transaction can reenter the service. */
    private static final class PendingFinish {
        final ActivityRecord activity;
        final PreparedActivityResult result;
        PublishedGrants grants;
        boolean deliverResult;
        Runnable accountCompletion;

        PendingFinish(ActivityRecord activity, PreparedActivityResult result) {
            this.activity = activity;
            this.result = result;
        }
    }

    /**
     * Close a selected group as one lifecycle decision. Mark every member before sending
     * transactions: a local or fast remote pause acknowledgement must not resume another
     * member of the group. Result capture still happens outside the lifecycle monitor.
     */
    private boolean finishTogether(ActivityRecord source, List<ActivityRecord> selected,
            String reason, int resultCode, PreparedActivityResult sourceResult) {
        return finishTogether(source, selected, reason, resultCode, sourceResult, () -> true);
    }

    private boolean finishTogether(ActivityRecord source, List<ActivityRecord> selected,
            String reason, int resultCode, PreparedActivityResult sourceResult,
            java.util.function.BooleanSupplier allowedAtCommit) {
        List<PendingFinish> prepared = new ArrayList<>();
        synchronized (mPm) {
            for (ActivityRecord r : selected) {
                int code = r == source ? resultCode : android.app.Activity.RESULT_CANCELED;
                PreparedActivityResult result = r == source && sourceResult != null
                        ? sourceResult : prepareActivityResult(r, code, null);
                prepared.add(new PendingFinish(r, result));
            }
        }
        // Publish URI grants before the lifecycle monitor (lock order: mPm, then this).
        for (PendingFinish pending : prepared) {
            if (pending.result != null && !selected.contains(pending.result.recipient)) {
                pending.grants = publishActivityResultGrants(pending.activity, pending.result);
            }
        }
        List<PendingFinish> accepted = new ArrayList<>();
        Set<ActivityRecord> immediateResults = new java.util.LinkedHashSet<>();
        try {
        synchronized (this) {
            if (isActivityRetired(source) || !allowedAtCommit.getAsBoolean()) return false;
            for (PendingFinish pending : prepared) {
                ActivityRecord r = pending.activity;
                if (isActivityRetired(r) || r.finishing) continue;
                // The only result with data is the source's. Accept it, with its
                // published grants, before marking any of the selected activities.
                pending.deliverResult = pending.result != null
                        && !selected.contains(pending.result.recipient)
                        && acceptActivityResultLocked(r, pending.result, pending.grants);
                accepted.add(pending);
            }
            for (PendingFinish pending : accepted) {
                ActivityRecord r = pending.activity;
                r.finishing = true;
                pending.accountCompletion = r.accountCompletion;
                r.accountCompletion = null;
            }
            for (PendingFinish pending : accepted) {
                ActivityRecord r = pending.activity;
                updateRotationLocked(r.taskId);
                if (pending.deliverResult) {
                    ActivityRecord recipient = pending.result.recipient;
                    queueActivityResultLocked(r, pending.result);
                    if (recipient.state == State.RESUMED) immediateResults.add(recipient);
                }
            }
            if (!accepted.isEmpty()) notifyTaskStackChangedLocked();
        }
        } finally {
            for (PendingFinish pending : prepared) {
                if (!pending.deliverResult) revokeActivityResultGrants(pending.grants);
            }
        }
        for (PendingFinish pending : accepted) {
            if (pending.accountCompletion != null) {
                try { pending.accountCompletion.run(); }
                catch (RuntimeException failure) {
                    SystemServer.log("Activity finish completion failed: " + failure);
                }
            }
        }
        updateTopResumed();
        for (ActivityRecord recipient : immediateResults) dispatchResumedResults(recipient);
        for (PendingFinish pending : accepted) {
            SystemServer.log("finishing " + pending.activity.name() + " (" + reason + ")");
            completeFinish(pending.activity);
        }
        return true;
    }

    private void dispatchResumedResults(ActivityRecord recipient) {
        final ProcessRecord app;
        final List<ResultInfo> results;
        synchronized (this) {
            app = recipient.app;
            if (isActivityRetired(recipient) || recipient.finishing || recipient.state != State.RESUMED
                    || app == null || app.thread == null || app.dead || app.exiting || app.pidSuperseded) return;
            results = takeResults(recipient);
        }
        if (results == null) return;
        ClientTransaction transaction = new ClientTransaction(app.thread);
        transaction.addTransactionItem(new ActivityResultItem(recipient.token, results));
        if (!schedule(app, recipient, transaction, "ActivityResultItem")) {
            synchronized (this) {
                // The restored record still owns these results after a failed
                // transaction. Keep them ahead of any newer pending results.
                if (!isActivityRetired(recipient) && !recipient.finishing) {
                    recipient.pendingResults.addAll(0, results);
                }
            }
        }
    }

    private record PreparedActivityResult(ActivityRecord recipient, int code, Intent data,
            ActivityCallerState.Snapshot caller, List<UriGrants.Grant> grants) {}

    private PreparedActivityResult prepareActivityResult(ActivityRecord source, int code, Intent data) {
        ActivityRecord recipient = source.resultTo;
        if (recipient == null) return null;
        data = normalizeMicrogCredentialResult(source.info.packageName,
                source.info.name, recipient.info.name, code, data);
        // Validate every URI before changing the activity lifecycle. Keep the
        // package generation used for grant preparation and caller history aligned.
        synchronized (mPm) {
            if (!activityCodeCurrent(source) || !activityCodeCurrent(recipient)) return null;
            UriGrants grants = mAm.uriGrants();
            int uid = source.targetCode.uid();
            List<UriGrants.Grant> needed = grants.prepareIntent(uid, recipient.info.packageName, data);
            ActivityCallerState.Snapshot caller = ActivityCallerState.capture(
                    new ActivityCallerState.Origin(source.targetCode, uid, source.info.packageName,
                            false, false), data, grants);
            return new PreparedActivityResult(recipient, code, data, caller, needed);
        }
    }

    /** A result's published URI grants: {@code owner} null when none; {@code refused} when not published. */
    private record PublishedGrants(IBinder owner, boolean refused) {
        static final PublishedGrants NONE = new PublishedGrants(null, false);
        static final PublishedGrants REFUSED = new PublishedGrants(null, true);
    }

    /**
     * Called without this monitor. The batch gets its own owner, which the receiving record
     * keeps once the result is accepted (revoked with the record), or which is revoked when
     * the commit is refused ({@link #revokeActivityResultGrants}).
     */
    private PublishedGrants publishActivityResultGrants(ActivityRecord source, PreparedActivityResult result) {
        if (result == null || result.grants.isEmpty()) return PublishedGrants.NONE;
        IBinder owner = new Binder("Activity result URI grants");
        synchronized (mPm) {
            if (!activityCodeCurrent(source) || !activityCodeCurrent(result.recipient)) return PublishedGrants.REFUSED;
            try {
                mAm.uriGrants().publish(owner, result.grants);
            } catch (SecurityException retired) {
                SystemServer.log("Activity result URI grants refused: " + retired.getMessage());
                return PublishedGrants.REFUSED;
            }
        }
        return new PublishedGrants(owner, false);
    }

    /**
     * Called without this monitor: publishes a prepared batch under a staging owner, which a
     * commit moves to the receiving record ({@link UriGrants#transferOwner}) and a refusal
     * revokes. A refused publication (a retired participant) throws SecurityException.
     */
    private PublishedGrants publishUriGrants(List<UriGrants.Grant> grants, String name) {
        if (grants == null || grants.isEmpty()) return PublishedGrants.NONE;
        IBinder owner = new Binder(name);
        mAm.uriGrants().publish(owner, grants);
        return new PublishedGrants(owner, false);
    }

    /** A start's published intent grants, or the refusal to rethrow where they are delivered. */
    private record StartGrants(PublishedGrants published, SecurityException refusal) {}

    /** Called without this monitor. */
    private StartGrants publishStartGrants(List<UriGrants.Grant> grants) {
        try {
            return new StartGrants(publishUriGrants(grants, "Activity start URI grants"), null);
        } catch (SecurityException refusal) {
            return new StartGrants(PublishedGrants.REFUSED, refusal);
        }
    }

    /**
     * Guarded by this: the record receiving the start's intent becomes the owner of its grants
     * (the grant table's monitor only, after this one). A refused publication fails the start
     * here, where it is delivered, as when it was published here.
     */
    private boolean keepStartGrantsLocked(ActivityRecord receiver, StartGrants grants) {
        if (grants.refusal() != null) {
            throw new SecurityException(grants.refusal().getMessage(), grants.refusal());
        }
        if (grants.published().owner() != null) {
            mAm.uriGrants().transferOwner(grants.published().owner(), receiver.token);
        }
        return true;
    }

    /** Guarded by this; never takes mPm (package currency is read without it). */
    private boolean acceptActivityResultLocked(ActivityRecord source, PreparedActivityResult result,
            PublishedGrants grants) {
        if (result == null || grants == null || grants.refused() || source.resultTo != result.recipient
                || !activityCodeCurrent(source) || !activityCodeCurrent(result.recipient)
                || isActivityRetired(result.recipient) || result.recipient.finishing) return false;
        // The receiving record owns the whole batch, even when delivery
        // waits for it to resume or attach to a replacement process.
        if (grants.owner() != null) result.recipient.resultGrantOwners.add(grants.owner());
        return true;
    }

    private void revokeActivityResultGrants(PublishedGrants grants) {
        if (grants != null && grants.owner() != null && mAm != null && mAm.uriGrants() != null) {
            mAm.uriGrants().revokeByOwner(grants.owner());
        }
    }

    /** The record's own grants and the grants of results it accepted. */
    private void revokeActivityGrants(ActivityRecord r) {
        if (mAm == null || mAm.uriGrants() == null) return;
        if (r.token != null) mAm.uriGrants().revokeByOwner(r.token);
        for (IBinder owner : r.resultGrantOwners) mAm.uriGrants().revokeByOwner(owner);
        r.resultGrantOwners.clear();
    }

    private static void queueActivityResultLocked(ActivityRecord source, PreparedActivityResult result) {
        IBinder callerToken = new Binder("Activity result caller");
        result.recipient.callerState.add(callerToken, result.caller);
        result.recipient.pendingResults.add(new PendingActivityResult(source,
                result.code, result.data, callerToken));
    }

    private boolean finish(ActivityRecord r, String reason, int resultCode, Intent resultData,
            boolean requireCurrentCode) {
        PreparedActivityResult result = prepareActivityResult(r, resultCode, resultData);
        // Publish URI grants before the lifecycle monitor (lock order: mPm, then this).
        PublishedGrants grants = publishActivityResultGrants(r, result);
        boolean delivered = false;
        try {
            synchronized (this) {
                if (!mActivities.contains(r) || r.state == State.DESTROYED
                        || requireCurrentCode && !activityCodeCurrent(r)) return false;
                if (r.finishing) return true;
                if (acceptActivityResultLocked(r, result, grants)) {
                    queueActivityResultLocked(r, result);
                    delivered = true;
                }
                r.finishing = true;
                accountActivityFinished(r);
                // The activity below may ask for another orientation (it gets the configuration
                // as it resumes).
                updateRotationLocked(r.taskId);
            }
        } finally {
            if (!delivered) revokeActivityResultGrants(grants);
        }
        SystemServer.log("finishing " + r.name() + " (" + reason + ")"
                + (result != null ? ", result " + resultCode + " to " + result.recipient.name() : ""));
        updateTopResumed();
        completeFinish(r);
        return true;
    }

    private void completeFinish(ActivityRecord r) {
        State state;
        synchronized (this) {
            // An earlier transaction's local callback may have already advanced
            // this record, or a dead process may have removed it entirely. Continue
            // from its current state (e.g. a pending resume may just have completed).
            if (!mActivities.contains(r) || r.state == State.DESTROYED) return;
            state = r.state;
        }
        switch (state) {
            case INITIALIZING:
                remove(r);
                return;
            case LAUNCHING:
            case RESUMING:
            case RESUMED:
                pause(r, true);
                return;
            case PAUSED:
            case STARTED:
                stop(r);
                return;
            case STOPPED:
                destroy(r);
                return;
            default:
                return;  // on its way
        }
    }

    /** Select whether Up navigation should build its parent stack in another task. */
    boolean shouldUpRecreateTask(ActivityRecord activity, String destinationAffinity) {
        synchronized (this) {
            if (isActivityRetired(activity) || activity.finishing) return false;
            // Task.shouldUpRecreateTaskLocked: a null destination affinity never matches a task.
            if (destinationAffinity == null) return true;
            AppTaskRecord task = mAppTasks.get(activity.taskId);
            if (task == null || !task.available(mPm)) return false;
            int uid = activity.targetCode.uid();
            if (!task.matchesAffinity(uid, destinationAffinity)) return true;
            if (!task.baseIntent.isDocument() || rootOf(task.id) != activity) return false;

            // A document root can finish into a preceding task of the same
            // affinity. A manually minimized window will not take its place.
            for (int i = mTaskOrder.indexOf(task.id) - 1; i >= 0; i--) {
                int behindId = mTaskOrder.get(i);
                if (mHiddenTasks.contains(behindId) && !mAppHiddenTasks.contains(behindId)) continue;
                AppTaskRecord behind = mAppTasks.get(behindId);
                if (behind != null && behind.available(mPm) && rootOf(behindId) != null) {
                    return !behind.matchesAffinity(uid, destinationAffinity);
                }
            }
            // As Android when no task is behind the document: finish into what is there.
            return false;
        }
    }

    /**
     * ActivityRecord.navigateUpTo, lite (NavUtils.navigateUpFromSameTask): the activities
     * of the caller's task above the up destination finish. When the destination is not in
     * the task, it is started in the task
     * first, as if it had been below, and the caller finishes (exec track, docs/exec.md:
     * Simon Tatham's Puzzles goes up to its chooser on a first launch).
     */
    boolean navigateUpTo(ActivityRecord r, Intent destIntent, String resolvedType,
            int resultCode, Intent resultData) {
        if (isActivityRetired(r)) return false;
        ComponentName dest = destIntent.getComponent();
        if (dest == null) {
            ActivityInfo info = resolve(destIntent, resolvedType, true);
            if (info == null) return false;
            dest = new ComponentName(info.packageName, info.name);
        }
        List<ActivityRecord> above = new ArrayList<>();
        ActivityRecord parent = null;
        synchronized (this) {
            if (isActivityRetired(r)) return false;
            for (int i = mActivities.indexOf(r); i >= 0; i--) {
                ActivityRecord a = mActivities.get(i);
                if (a.taskId != r.taskId || a.finishing || a.state == State.DESTROYED) continue;
                if (a != r && a.component().equals(dest)) {
                    parent = a;
                    break;
                }
                above.add(a);
            }
        }
        SystemServer.log("navigateUpTo " + dest.flattenToShortString() + " from " + r.name()
                + (parent != null ? ": back to it in task " + r.taskId
                        : ": not in task " + r.taskId + ", starting it there"));
        PreparedActivityResult upResult = prepareActivityResult(r, resultCode, resultData);
        if (parent == null) {
            Intent up = new Intent(destIntent);
            up.setComponent(dest);
            up.removeFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            ActivityRecord[] started = new ActivityRecord[1];
            java.util.function.BooleanSupplier previous = mVerifiedPublication.get();
            mVerifiedPublication.set(() -> !isActivityRetired(r)
                    && (previous == null || previous.getAsBoolean()));
            final int result;
            try {
                result = start(r.app != null ? r.app.thread : null, up, resolvedType,
                        r.info.packageName, r.token, null, -1, started);
            } catch (SecurityException failure) {
                if (isActivityRetired(r)) return false;
                throw failure;
            } finally {
                if (previous == null) mVerifiedPublication.remove(); else mVerifiedPublication.set(previous);
            }
            if (result != ActivityManager.START_SUCCESS) return false;
        }
        if (isActivityRetired(r)) return false;
        return finishTogether(r, above, "navigateUpTo", resultCode, upResult);
    }

    private void stop(ActivityRecord r) {
        boolean finishNoHistory;
        synchronized (this) {
            finishNoHistory = !r.finishing
                    && ((r.intent.getFlags() & Intent.FLAG_ACTIVITY_NO_HISTORY) != 0
                        || (r.info.flags & ActivityInfo.FLAG_NO_HISTORY) != 0)
                    && !isVisible(r);
        }
        if (finishNoHistory) {
            // A no-history activity that becomes invisible leaves the task while
            // its client completes stop and destroy. Recheck visibility before
            // committing in case the user brought it back in the meantime.
            finishTogether(r, List.of(r), "stop-no-history", android.app.Activity.RESULT_CANCELED, null,
                    () -> !r.finishing && !isVisible(r));
            return;
        }
        if (r.app == null || r.app.thread == null) {
            synchronized (this) {
                r.state = State.STOPPED;
                if (r.finishing) {
                    remove(r);
                    return;
                }
            }
            return;
        }
        setState(r, State.STOPPING);
        ClientTransaction t = new ClientTransaction(r.app.thread);
        t.addTransactionItem(new StopActivityItem(r.token));
        schedule(r, t, "StopActivityItem");
    }

    private void destroy(ActivityRecord r) {
        if (r.app == null || r.app.thread == null) {
            remove(r);
            return;
        }
        setState(r, State.DESTROYING);
        ClientTransaction t = new ClientTransaction(r.app.thread);
        synchronized (this) {
            if (r.activityWindowGrant != null) {
                r.activityWindowGrant = null;
                r.activityWindowMode = null;
                t.addTransactionItem(GesherActivityWindowModeItem.revoke(r.token));
            }
        }
        t.addTransactionItem(new DestroyActivityItem(r.token, r.finishing));
        schedule(r, t, "DestroyActivityItem");
    }

    private void schedule(ActivityRecord r, ClientTransaction t, String what) {
        schedule(r.app, r, t, what);
    }

    private boolean schedule(ProcessRecord target, ActivityRecord r, ClientTransaction t, String what) {
        if (target == null || target.thread == null) return false;
        SystemServer.log("scheduleTransaction " + what + " to " + r.name() + " in " + target);
        try {
            target.thread.scheduleTransaction(t);
            return true;
        } catch (RemoteException e) {
            SystemServer.log("scheduleTransaction to " + target + " failed: " + e);
            return false;
        }
    }

    private void setState(ActivityRecord r, State state) {
        synchronized (this) {
            r.state = state;
            noteShortcutForeground(null, 0);
            notifyAll();
        }
    }

    private void remove(ActivityRecord r) {
        ProcessRecord check = null;
        List<ActivityRecord> released = new ArrayList<>();
        synchronized (this) {
            recordUsage(r, ActivityUsageHistory.State.TERMINATED);
            activityEnded(r);
            r.state = State.DESTROYED;
            accountActivityFinished(r);
            mActivities.remove(r);
            for (ActivityRecord a : mActivities) {
                if (a.waitingFor == r) {
                    a.waitingFor = null;
                    if (a.state == State.INITIALIZING && !a.finishing
                            && a.app != null && a.app.ready) released.add(a);
                }
            }
            if (r.app != null) {
                r.app.activities.remove(r);
                // ActivityManagerService kills the process of a removed task; here the
                // process is told to exit, unless something else keeps it.
                if (r.app.activities.isEmpty() && r.finishing && !r.preserveProcessOnFinish) check = r.app;
            }
            updateIdle();
            if (r == mTopResumed) mTopResumed = null;
            if (topOf(r.taskId) == null) {
                mTaskOrder.remove(Integer.valueOf(r.taskId));
                mTaskRotation.delete(r.taskId);
            }
            notifyAll();
        }
        updateTopResumed();
        revokeActivityGrants(r);
        for (ActivityRecord child : released) realStartActivity(child);
        realizeTaskHistory(r.taskId);
        maybeExit(check);
    }

    /** The record of a token, or null for a token this server did not hand out. */
    ActivityRecord forToken(IBinder token) {
        synchronized (this) {
            for (ActivityRecord r : mActivities) {
                if (r.token == token) return r;
            }
        }
        return null;
    }

    boolean isActivityRetired(ActivityRecord r) {
        synchronized (this) {
            return r == null || !mActivities.contains(r) || r.state == State.DESTROYED
                    || !activityCodeCurrent(r);
        }
    }

    /** Return false for retirement; a live Activity still requires its real owner. */
    boolean requireActivityOwner(ActivityRecord r) {
        if (isActivityRetired(r)) return false;
        Runnable beforeAuthentication = mBeforeActivityOwnerAuthentication;
        if (beforeAuthentication != null) beforeAuthentication.run();
        final boolean internal;
        final String name;
        try {
            // Authenticate outside the lifecycle monitor. A process/package may
            // retire during this step; retirement is not a forged-owner error.
            internal = mAm.callers().isSystem();
            name = internal ? null : mAm.callers().callerPackage();
        } catch (SecurityException failure) {
            if (isActivityRetired(r)) return false;
            throw failure;
        }
        synchronized (this) {
            if (isActivityRetired(r)) return false;
            if (internal) return true;
            ProcessRecord process = callerProcess(Binder.getCallingPid());
            if (r.app == null || r.app != process || process.exiting
                    || !name.equals(r.info.packageName)) {
                throw new SecurityException("Activity does not belong to the calling process");
            }
            return true;
        }
    }

    ActivityCallerState.Snapshot callerSnapshot(IBinder activityToken,
            IBinder callerToken, boolean initial) {
        synchronized (this) {
            ActivityRecord record = forToken(activityToken);
            if (record == null || record.state == State.DESTROYED || !activityCodeCurrent(record)) return null;
            return record.callerState.get(initial ? record.initialCallerInfoAccessToken : callerToken);
        }
    }

    ActivityCallerState.Snapshot visibleCaller(IBinder activityToken, IBinder callerToken,
            boolean initial) {
        boolean internal = mAm.callers().isSystem();
        String name = internal ? null : mAm.callers().callerPackage();
        ActivityCallerState.Snapshot snapshot = callerSnapshot(activityToken, callerToken, initial);
        return snapshot != null && snapshot.visibleTo(name, Binder.getCallingUid(), internal) ? snapshot : null;
    }

    int checkActivityCallerContentUriPermission(IBinder activityToken, IBinder callerToken,
            Uri uri, int modeFlags, int userId) {
        if (Binder.getCallingUid() < 0) throw new IllegalArgumentException("Caller UID must not be negative");
        ActivityCallerState.validateQuery(uri, modeFlags, userId);
        // As UGM's full check: validate arguments and the current querying app's
        // access before looking up either the activity or its historical caller.
        boolean access = mAm.callers().isSystem();
        if (!access) {
            String name = mAm.callers().callerPackage();
            synchronized (mPm) {
                access = mAm.uriGrants().canAccessForCaller(mPm.get(name), uri, modeFlags, userId);
            }
        }
        if (!access) throw new SecurityException("The querying app cannot access this content URI");
        ActivityCallerState.Snapshot snapshot = callerSnapshot(activityToken, callerToken, false);
        return snapshot != null && snapshot.allows(uri, modeFlags, userId)
                ? PackageManager.PERMISSION_GRANTED : PackageManager.PERMISSION_DENIED;
    }

    /** Whether the activity is the top of its task (and so visible once resumed). */
    boolean isTopOfTask(ActivityRecord r) {
        synchronized (this) {
            return topOf(r.taskId) == r;
        }
    }

    /** The package of the host launcher (desktop shortcut, taskbar, Start): Android's home. */
    static final String HOME_PACKAGE = "com.gesher.launcher";

    /**
     * Whether Back on {@code r} with nothing left to go back to moves its task to the back
     * instead of finishing it (ActivityClientController.onBackPressed): the last running
     * activity of a task whose root the home screen launched with its launcher intent, as
     * Android keeps an app the user opened from home (ActivityRecord.isMainIntent,
     * LAUNCH_SOURCE_TYPE_HOME). Any other root finishes. If so, moves the task to the back
     * (decided and moved under one lock, so an activity started meanwhile is not sent back
     * with it) and returns true.
     */
    boolean moveTaskToBackOnBack(ActivityRecord r) {
        int taskId = r.taskId;
        synchronized (this) {
            if (!backMovesTaskToBackLocked(r)) return false;
            if (!mHiddenTasks.add(taskId)) return true;
            notifyTaskStackChangedLocked();
        }
        stopHiddenTask(taskId);
        return true;
    }

    private boolean backMovesTaskToBackLocked(ActivityRecord r) {
        if (topOf(r.taskId) != r) return false;
        for (ActivityRecord a : mActivities) {
            if (a.taskId == r.taskId && !a.finishing && a.state != State.DESTROYED) {
                // The root itself, its task's last activity (AOSP: r == rootActivity).
                return a == r && HOME_PACKAGE.equals(a.launchedFromPackage)
                        && isMainIntent(a.intent);
            }
        }
        return false;
    }

    /** ActivityRecord.isMainIntent: MAIN with LAUNCHER as its only category, no data. */
    private static boolean isMainIntent(Intent intent) {
        return intent != null && Intent.ACTION_MAIN.equals(intent.getAction())
                && intent.getCategories() != null && intent.getCategories().size() == 1
                && intent.hasCategory(Intent.CATEGORY_LAUNCHER)
                && intent.getData() == null && intent.getType() == null;
    }

    /** Whether the activity is its task's root (the bottom one not finishing). */
    boolean isTaskRoot(ActivityRecord r) {
        synchronized (this) {
            for (ActivityRecord a : mActivities) {
                if (a.taskId == r.taskId && !a.finishing && a.state != State.DESTROYED) {
                    return a == r;
                }
            }
            return false;
        }
    }

    // --- reports from the app (ActivityClientController) --------------------------------

    void activityResumed(ActivityRecord r) {
        List<ActivityRecord> toStop;
        List<ActivityRecord> toStart;
        boolean coveredByNativeUi;
        synchronized (this) {
            r.savedState = null; // AOSP drops the snapshot only after resumed acknowledgment.

            // A pause or a finish may already be on its way (startActivity or finish() in
            // onResume).
            if (r.app != null && !r.app.dead && (r.state == State.LAUNCHING && !r.launchingPaused
                    || r.state == State.RESUMING || r.state == State.PAUSING)) {
                recordUsage(r, ActivityUsageHistory.State.RESUMED);
            }
            if (r.state == State.LAUNCHING || r.state == State.RESUMING) r.state = State.RESUMED;
            coveredByNativeUi = (r.nativeUiCount > 0 || r.chooserCoverCount > 0)
                    && r.state == State.RESUMED;
            toStop = stopping(r);
            toStart = starting();
            notifyAll();
        }
        SystemServer.log("activityResumed: " + r.name());
        if (coveredByNativeUi) pause(r, false, false);
        for (ActivityRecord a : toStop) stop(a);
        for (ActivityRecord a : toStart) makeVisible(a);
        boolean pending;
        synchronized (this) {
            // The configuration changed (a locale change, its task resized) while it was on
            // its way to the front.
            pending = r.configPending && r.state == State.RESUMED;
        }
        if (pending) ensureConfiguration(r);
        updateTopResumed();
    }

    void activityIdle(ActivityRecord r) {
        List<ActivityRecord> toStop;
        synchronized (this) {
            r.idle = true;
            toStop = stopping(r);
            notifyAll();
        }
        SystemServer.log("activityIdle: " + r.name());
        for (ActivityRecord a : toStop) stop(a);
    }

    /**
     * ActivityRecord.onWindowsDrawn: the first frame of the activity's window was drawn in
     * its process (ActivityClientController#windowsDrawn). A launch waiting for the activity
     * is complete ({@link #waitForStarted}); unlike idle, it stops no activity behind it.
     * {@code callingPid}: the reporting process, which must still be the record's live
     * process now (the server's own pid reports for in-process records).
     *
     * <p>The report is one way and can be overtaken by the process's death: a process that
     * draws and dies before the server reads the report fails the launch it was waiting
     * for (START_CANCELED). That is accepted: the app is gone moments after its first
     * frame, and a report from a dead process cannot be told apart from a stale one.
     */
    void activityWindowsDrawn(ActivityRecord r, int callingPid) {
        synchronized (this) {
            if (r.drawn || r.state == State.DESTROYED || !mActivities.contains(r)) return;
            if (callingPid != android.os.Process.myPid()) {
                ProcessRecord caller = processByPid(callingPid);
                if (caller == null || r.app != caller) return;
            }
            r.drawn = true;
            notifyAll();
        }
        SystemServer.log("activityWindowsDrawn: " + r.name());
    }

    /**
     * ActivityTaskSupervisor.processStoppingAndFinishingActivities: the activities paused
     * for another one are stopped once an activity in front of them reports it is resumed
     * (it is visible) or idle, if they are no longer visible ({@link #isVisible}: an
     * activity under a translucent or floating one stays paused, visible). Guarded by this.
     */
    private List<ActivityRecord> stopping(ActivityRecord reporting) {
        List<ActivityRecord> toStop = new ArrayList<>();
        for (ActivityRecord a : mActivities) {
            if (a != reporting && a.stopWhenIdle && a.state == State.PAUSED && !a.finishing
                    && !isVisible(a)) {
                a.stopWhenIdle = false;
                toStop.add(a);
            }
        }
        return toStop;
    }

    /**
     * EnsureActivitiesVisibleHelper, lite: whether an activity is visible. A task moved to
     * the back (its window minimized) shows nothing; in a task, an activity is visible
     * unless one above it occludes it (one that is not translucent or floating:
     * ActivityRecord.occludesParent). Tasks are windows of their own on the Windows
     * desktop (Android's desktop windowing), so another task never hides this one's
     * activities. Guarded by this.
     */
    private boolean isVisible(ActivityRecord a) {
        if (a.finishing || a.state == State.DESTROYED || a.state == State.DESTROYING) return false;
        if (mHiddenTasks.contains(a.taskId) || exactAlarmSettingsCoversTask(a.taskId)) return false;
        for (int i = mActivities.size() - 1; i >= 0; i--) {
            ActivityRecord above = mActivities.get(i);
            if (above == a) return true;
            if (above.taskId != a.taskId || above.finishing || above.state == State.DESTROYED) {
                continue;
            }
            if (!above.translucent) return false;
        }
        return true;
    }

    /** Whether the activity is visible (willActivityBeVisible). */
    synchronized boolean willBeVisible(ActivityRecord a) {
        return isVisible(a);
    }

    /**
     * The stopped activities that are visible again (the one above them finished, went
     * translucent, or their task came to the front): to be started, not resumed. Guarded
     * by this.
     */
    private List<ActivityRecord> starting() {
        List<ActivityRecord> toStart = new ArrayList<>();
        for (ActivityRecord a : mActivities) {
            if (a.state == State.STOPPED && a.app != null && a.app.ready && !a.finishing
                    && isVisible(a)) {
                toStart.add(a);
            }
        }
        return toStart;
    }

    /**
     * ActivityRecord.makeActiveIfNeeded for an activity that is visible but not in front:
     * StartActivityItem (onRestart, onStart; its window shows again), not resumed.
     */
    private void makeVisible(ActivityRecord r) {
        synchronized (this) {
            if (r.state != State.STOPPED || r.finishing || r.app == null || !r.app.ready
                    || r.app.thread == null || !mActivities.contains(r) || !isVisible(r)) return;
            r.state = State.STARTED;
            notifyAll();
        }
        // A configuration change that came meanwhile waits until it is resumed (configPending).
        ClientTransaction t = new ClientTransaction(r.app.thread);
        t.addTransactionItem(new StartActivityItem(r.token, null /* sceneTransitionInfo */));
        schedule(r, t, "StartActivityItem (visible, not resumed)");
    }

    /**
     * ActivityClientController.moveActivityTaskToBack (the user minimized the task's window,
     * or the activity asked: Activity.moveTaskToBack): the task is no longer visible. Its
     * resumed activity is paused, then stopped; the other visible ones are stopped (each
     * saves its state, ActivityThread's handleStopActivity).
     */
    boolean moveTaskToBack(ActivityRecord r, boolean nonRoot) {
        int taskId = r.taskId;
        synchronized (this) {
            if (!nonRoot) {
                // Only the task's root activity may move it back (Android's rule).
                ActivityRecord root = null;
                for (ActivityRecord a : mActivities) {
                    if (a.taskId == taskId && !a.finishing) {
                        root = a;
                        break;
                    }
                }
                if (root != r) return false;
            }
            if (!mHiddenTasks.add(taskId)) return true;
            notifyTaskStackChangedLocked();
        }
        stopHiddenTask(taskId);
        return true;
    }

    /**
     * A task moved to the back (in mHiddenTasks): its resumed activity is paused, then
     * stopped; the other visible ones are stopped (each saves its state, ActivityThread's
     * handleStopActivity). The top resumed activity is another visible task's now, if any.
     */
    private void stopHiddenTask(int taskId) {
        List<ActivityRecord> toPause = new ArrayList<>();
        List<ActivityRecord> toStop = new ArrayList<>();
        synchronized (this) {
            if (!mHiddenTasks.contains(taskId)) return;
            for (ActivityRecord a : mActivities) {
                if (a.taskId != taskId || a.finishing || a.app == null) continue;
                switch (a.state) {
                    case LAUNCHING:
                    case RESUMING:
                    case RESUMED:
                        toPause.add(a);
                        break;
                    case PAUSED:
                    case STARTED:
                        toStop.add(a);
                        break;
                    default:
                        break;
                }
            }
        }
        SystemServer.log("moving task " + taskId + " to the back: " + toPause.size()
                + " to pause, " + toStop.size() + " to stop");
        // The top resumed activity is another visible task's now, if any.
        updateTopResumed();
        for (ActivityRecord a : toPause) pause(a, false);
        for (ActivityRecord a : toStop) stop(a);
    }

    /**
     * IActivityTaskManager.moveTaskToFront (the user restored or activated the task's
     * window): the task is visible again and the focused one; its top activity is resumed
     * if it was not (other tasks' top activities stay resumed: multi-resume), the ones
     * visible under it started, and it becomes the top resumed activity.
     */
    @Override
    public void moveTaskToFront(IApplicationThread app, String callingPackage, int taskId,
            int flags, Bundle options) {
        moveTaskToFront(taskId, null,
                (flags & com.gesher.app.window.AppWindows.MOVE_TASK_FROM_WINDOW) != 0);
    }

    private void moveTaskToFront(int taskId, AppTaskRecord requiredTask) {
        moveTaskToFront(taskId, requiredTask, false);
    }

    /**
     * {@code fromWindow}: the user activated the task's desktop window (Gesher's window
     * activation, AppWindows.MOVE_TASK_FROM_WINDOW), which can be late for a task its app's
     * window just covered (settlingAppTaskLocked).
     */
    private void moveTaskToFront(int taskId, AppTaskRecord requiredTask, boolean fromWindow) {
        moveTaskToFront(taskId, requiredTask, fromWindow, false);
    }

    private void moveTaskToFront(int taskId, AppTaskRecord requiredTask, boolean fromWindow,
            boolean fromLaunch) {
        boolean history;
        synchronized (this) {
            if (requiredTask != null && !hasAppTaskLocked(requiredTask)) return;
            if (fromWindow && settlingAppTaskLocked(taskId)) {
                SystemServer.log("task " + taskId + " stays behind its app's task in front:"
                        + " its window was activated as that task came to the front");
                return;
            }
            ActivityRecord activity = topOf(taskId);
            history = activity != null && activity.deferredHistory;
            if (history) { mHiddenTasks.remove(taskId); focusTaskLocked(taskId); }
        }
        if (history) { realizeTaskHistory(taskId); return; }
        ActivityRecord top;
        ActivityRecord pause = null;
        boolean resumeNow = false;
        boolean launchNow = false;
        boolean needProcess = false;
        List<ActivityRecord> toStart;
        boolean wasHidden;
        boolean refocused;
        synchronized (this) {
            if (requiredTask != null && !hasAppTaskLocked(requiredTask)) return;
            wasHidden = mHiddenTasks.remove(taskId);
            top = topOf(taskId);
            if (top == null) return;
            refocused = mTaskOrder.isEmpty() || mTaskOrder.get(mTaskOrder.size() - 1) != taskId;
            focusTaskLocked(taskId);
            if (top.app == null) {
                ProcessRecord proc = processFor(top.info.packageName,
                        componentProcess(top.info.packageName, top.info.processName));
                if (proc != null && proc.ready) {
                    attach(top, proc);
                    top.state = State.INITIALIZING;
                    launchNow = true;
                } else if (proc != null) {
                    attach(top, proc);
                    top.state = State.INITIALIZING;
                } else {
                    top.state = State.INITIALIZING;
                    needProcess = true;
                }
            } else if (!top.app.ready) {
                return;
            } else {
                switch (top.state) {
                    case PAUSED:
                    case STARTED:
                    case STOPPING:
                    case STOPPED:
                        // A launch can reuse or reorder a live activity.
                        // Its previous foreground activity must pause first.
                        ActivityRecord previous = requiredTask != null || fromLaunch ? front(top) : null;
                        if (previous == null) {
                            resumeNow = true;
                        } else {
                            top.waitingFor = previous;
                            top.resumeAfterPause = true;
                            if (previous.state != State.PAUSING) pause = previous;
                        }
                        break;
                    case PAUSING:
                        // A task may be restored before its move-to-back pause
                        // completes. Resume it on that acknowledgement.
                        if (wasHidden || requiredTask != null || fromLaunch) {
                            top.resumeAfterPause = true;
                        } else {
                            if (!wasHidden && !refocused) return;
                            top = null;
                        }
                        break;
                    default:
                        // Resumed, or on its way to it.
                        if (!wasHidden && !refocused) return;  // in front already
                        top = null;
                }
            }
            toStart = starting();
            if (top != null) toStart.remove(top);
        }
        SystemServer.log("moving task " + taskId + " to the front"
                + (top != null ? ": " + (launchNow ? "launching " : "resuming ") + top.name() : ""));
        if (needProcess) {
            startProcess(top.info.packageName,
                    componentProcess(top.info.packageName, top.info.processName),
                    "activity " + top.name(), top.inheritedWindowMode);
        }
        if (launchNow) realStartActivity(top);
        if (pause != null) pause(pause, false);
        if (resumeNow) resume(top);
        for (ActivityRecord a : toStart) makeVisible(a);
        updateTopResumed();
    }

    /**
     * Activity.setTranslucent (convertToTranslucent / convertFromTranslucent): whether the
     * activity occludes the ones below it changes; those now visible are started, those
     * now hidden stopped.
     */
    boolean setTranslucent(ActivityRecord r, boolean translucent) {
        List<ActivityRecord> toStop = new ArrayList<>();
        List<ActivityRecord> toStart;
        synchronized (this) {
            if (r.translucent == translucent) return true;
            r.translucent = translucent;
            for (ActivityRecord a : mActivities) {
                if (a != r && (a.state == State.PAUSED || a.state == State.STARTED)
                        && !a.finishing && a.app != null && !isVisible(a)) {
                    a.stopWhenIdle = false;
                    toStop.add(a);
                }
            }
            toStart = starting();
        }
        SystemServer.log(r.name() + (translucent ? " converted to translucent"
                : " converted from translucent"));
        for (ActivityRecord a : toStop) stop(a);
        for (ActivityRecord a : toStart) makeVisible(a);
        realizeTaskHistory(r.taskId);
        return true;
    }

    void activityPaused(ActivityRecord r) {
        List<ActivityRecord> launch = new ArrayList<>();
        List<ActivityRecord> resumeAfter = new ArrayList<>();
        ActivityRecord resume = null;
        boolean finishing;
        boolean stopNow;
        boolean needProcess = false;
        ActivityRecord processTarget = null;
        synchronized (this) {
            // Covered launches acknowledge the PauseActivityItem actually sent;
            // an already started visible activity may also acknowledge a pause.
            if (r.state != State.PAUSING && r.state != State.STARTED
                    && (r.state != State.LAUNCHING || !r.launchingPaused)) return;
            if (r.app != null && !r.app.dead) recordUsage(r, ActivityUsageHistory.State.PAUSED);
            r.launchingPaused = false;
            r.state = State.PAUSED;
            noteShortcutForeground(null, 0);
            finishing = r.finishing;
            // Paused as its task went to the back: stopped now (nothing in front of it will
            // report idle).
            stopNow = !finishing && (mHiddenTasks.contains(r.taskId) || exactAlarmSettingsCoversTask(r.taskId));
            if (stopNow) r.stopWhenIdle = false;
            for (ActivityRecord a : mActivities) {
                if (a.waitingFor == r) {
                    a.waitingFor = null;
                    boolean requestedResume = a.resumeAfterPause;
                    a.resumeAfterPause = false;
                    if (a.state == State.INITIALIZING && !a.finishing && a.app != null && a.app.ready) {
                        launch.add(a);
                    } else if (requestedResume && !a.finishing && a.app != null
                            && !mHiddenTasks.contains(a.taskId) && topOf(a.taskId) == a) {
                        // The handoff is consumed even when a newer launch or
                        // move-to-back made its captured destination obsolete.
                        resumeAfter.add(a);
                    }
                }
            }
            if (r.resumeAfterPause && r.waitingFor == null) {
                r.resumeAfterPause = false;
                if (!finishing && !mHiddenTasks.contains(r.taskId) && topOf(r.taskId) == r) {
                    resumeAfter.add(r);
                }
            }
            if (launch.isEmpty() && finishing) {
                // TaskFragment.resumeTopActivity: the activity under it in the task, else
                // the most recent one of another task.
                resume = topOf(r.taskId);
                if (resume == null) {
                    // Another visible task's top (with multi-resume, usually resumed already).
                    ActivityRecord next = topResumedCandidateLocked();
                    if (next != null && next.taskId != r.taskId) resume = next;
                }
                if (resume != null && resume.app == null) {
                    ProcessRecord proc = processFor(resume.info.packageName,
                            componentProcess(resume.info.packageName, resume.info.processName));
                    if (proc != null && proc.ready) {
                        attach(resume, proc);
                        resume.state = State.INITIALIZING;
                        launch.add(resume);
                    } else if (proc != null) {
                        attach(resume, proc);
                        resume.state = State.INITIALIZING;
                    } else {
                        resume.state = State.INITIALIZING;
                        needProcess = true;
                        processTarget = resume;
                    }
                    resume = null;
                }
                if (resume != null) {
                    switch (resume.state) {
                        case PAUSED:
                        case STARTED:
                        case STOPPING:
                        case STOPPED:
                            break;
                        default:
                            resume = null;  // already on its way to the front
                    }
                }
            }
            boolean settingsCovered = exactAlarmSettingsCoversTask(r.taskId);
            boolean resumeNativeUi = !settingsCovered && r.resumeAfterExactAlarmSettings
                    || r.nativeUiCount == 0 && r.resumeAfterNativeUi
                    || r.chooserCoverCount == 0 && r.resumeAfterChooser;
            if (!settingsCovered) r.resumeAfterExactAlarmSettings = false;
            if (r.nativeUiCount == 0) r.resumeAfterNativeUi = false;
            if (r.chooserCoverCount == 0) r.resumeAfterChooser = false;
            if (resumeNativeUi && !settingsCovered && r.nativeUiCount == 0 && r.chooserCoverCount == 0
                    && !finishing && !stopNow && r.app != null && !r.app.pidSuperseded
                    && mProcesses.contains(r.app) && mActivities.contains(r) && activityEnabled(r)
                    && topOf(r.taskId) == r) {
                resume = r;
            }
            notifyAll();
        }
        SystemServer.log("activityPaused: " + r.name());
        if (needProcess && processTarget != null) {
            startProcess(processTarget.info.packageName,
                    componentProcess(processTarget.info.packageName, processTarget.info.processName),
                    "activity " + processTarget.name(), processTarget.inheritedWindowMode);
        }
        for (ActivityRecord a : launch) realStartActivity(a);
        if (finishing) realizeTaskHistory(r.taskId);
        for (ActivityRecord a : resumeAfter) resume(a);
        if (resume != null) resume(resume);
        if (finishing || stopNow) stop(r);
    }

    void activityStopped(ActivityRecord r, Bundle savedState) {
        activityStopped(r, savedState, null);
    }

    void activityStopped(ActivityRecord r, Bundle savedState, PersistableBundle persistentState) {
        boolean destroy;
        synchronized (this) {
            // The client can report a stop after the server has already scheduled a resume.
            // Like ActivityRecord.activityStopped, only finish and save the outstanding stop.
            if (r.state != State.STOPPING) return;
            // Null reports include stop timeouts, not a newly committed snapshot.
            if (savedState != null) r.savedState = savedState;
            if (persistentState != null) r.persistentState = persistentState;
            if (r.app != null && !r.app.dead) recordUsage(r, ActivityUsageHistory.State.STOPPED);
            r.state = State.STOPPED;
            noteShortcutForeground(null, 0);
            destroy = r.finishing;
            notifyAll();
        }
        SystemServer.log("activityStopped: " + r.name());
        if (destroy) destroy(r);
    }

    void activityDestroyed(ActivityRecord r) {
        SystemServer.log("activityDestroyed: " + r.name());
        remove(r);
    }

    // --- configuration changes (locale track, ADR 0049) --------------------------------

    /**
     * The configuration changed (Windows' languages or formats; a package's app locales):
     * each running process of {@code packageName} (null: every package) gets the new one
     * (ConfigurationChangeItem: its resources, default locales and non-UI components'
     * onConfigurationChanged), then each of its activities is relaunched, or told
     * (ActivityConfigurationChangeItem: onConfigurationChanged) when it handles every change
     * ({@code android:configChanges}), as WindowProcessController.dispatchConfiguration and
     * ActivityRecord.ensureActivityConfiguration do. An activity that is not resumed is
     * relaunched or told when it is.
     */
    void dispatchConfiguration(String packageName) {
        List<ProcessRecord> processes = new ArrayList<>();
        synchronized (this) {
            for (ProcessRecord p : mProcesses) {
                if (p.exiting || !p.ready || p.packageName == null || p.config == null) continue;
                boolean containsPackage = packageName == null || packageName.equals(p.packageName);
                if (!containsPackage) {
                    for (ActivityRecord activity : p.activities) {
                        if (packageName.equals(activity.info.packageName)) { containsPackage = true; break; }
                    }
                }
                if (containsPackage) processes.add(p);
            }
        }
        for (ProcessRecord p : processes) {
            Configuration config = LocaleManagerService.configurationFor(p.packageName);
            List<ActivityRecord> activities;
            int diff;
            synchronized (this) {
                diff = p.config.diff(config);
                p.config = config;
                activities = new ArrayList<>(p.activities);
            }
            if (diff != 0) {
                ClientTransaction t = new ClientTransaction(p.thread);
                t.addTransactionItem(new ConfigurationChangeItem(config,
                        Context.DEVICE_ID_DEFAULT));
                SystemServer.log("scheduleTransaction ConfigurationChangeItem to " + p + ": "
                        + config.getLocales().toLanguageTags() + " (changes 0x"
                        + Integer.toHexString(diff) + ", seq " + config.seq + ")");
                try {
                    p.thread.scheduleTransaction(t);
                } catch (RemoteException e) {
                    SystemServer.log("scheduleTransaction to " + p + " failed: " + e);
                }
            }
            for (ActivityRecord r : activities) ensureConfiguration(r);
        }
    }

    /** ActivityRecord.ensureActivityConfiguration: now if resumed, else when it is. */
    private void ensureConfiguration(ActivityRecord r) {
        synchronized (this) {
            if (r.config == null || r.app == null || r.finishing) return;
            if (r.state != State.RESUMED) {
                r.configPending = true;
                return;
            }
        }
        ClientTransaction t = new ClientTransaction(r.app.thread);
        String what = configurationItem(r, t, null);
        if (what == null) return;
        if (what.startsWith("ActivityRelaunchItem")) {
            t.addTransactionItem(new ResumeActivityItem(r.token, false /* isForward */,
                    false /* shouldSendCompatFakeFocus */));
            synchronized (this) {
                r.idle = false;
            }
            setState(r, State.RESUMING);
            what += ", ResumeActivityItem";
        }
        schedule(r, t, what);
    }

    /**
     * Adds what the activity needs for the package's current configuration to {@code t}:
     * nothing (null), an ActivityConfigurationChangeItem when it handles every change, else
     * an ActivityRelaunchItem (with {@code results}); returns its description.
     */
    private String configurationItem(ActivityRecord r, ClientTransaction t,
            List<ResultInfo> results) {
        return configurationItem(r, t, results, LocaleManagerService.configurationFor(r.info.packageName));
    }

    private String configurationItem(ActivityRecord r, ClientTransaction t,
            List<ResultInfo> results, Configuration global) {
        Configuration config;
        Rect task;
        int rotation;
        int diff;
        synchronized (this) {
            if (r.config == null) return null;
            task = taskBoundsLocked(r.taskId);
            rotation = mTaskRotation.get(r.taskId, Surface.ROTATION_0);
            config = effectiveConfiguration(global, task, rotation);
            // Size changes within the buckets its resources care about do not count.
            diff = android.window.SizeConfigurationBuckets.filterDiff(
                    r.config.diffPublicOnly(config), r.config, config, r.sizeBuckets);
            r.config = config;
            r.configPending = false;
        }
        if (diff == 0) return null;
        Configuration override = taskOverride(task, rotation, global);
        ActivityWindowInfo windowInfo = windowInfo(task);
        int handled = r.info.getRealConfigChanged();
        String changes = "changes 0x" + Integer.toHexString(diff) + ", handles 0x"
                + Integer.toHexString(handled) + ", " + config.getLocales().toLanguageTags()
                + ", " + config.screenWidthDp + "x" + config.screenHeightDp + " dp"
                + (rotation != Surface.ROTATION_0 ? ", " + TaskConfiguration.rotationName(rotation)
                        : "");
        if ((diff & ~handled) == 0) {
            t.addTransactionItem(new ActivityConfigurationChangeItem(r.token, override,
                    windowInfo, Display.DEFAULT_DISPLAY));
            return "ActivityConfigurationChangeItem (" + changes + ")";
        }
        t.addTransactionItem(new ActivityRelaunchItem(r.token, results,
                null /* pendingNewIntents */, diff,
                new MergedConfiguration(global, override),
                true /* preserveWindow */, windowInfo, Display.DEFAULT_DISPLAY));
        return "ActivityRelaunchItem (" + changes + ")";
    }

    static int taskOf(ActivityRecord r) {
        return r != null ? r.taskId : ActivityTaskManager.INVALID_TASK_ID;
    }
}
