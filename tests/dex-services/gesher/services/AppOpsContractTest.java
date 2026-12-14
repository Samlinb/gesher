/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.Manifest;
import android.app.ActivityThread;
import android.app.AppOpsManager;
import android.app.AsyncNotedAppOp;
import android.app.IApplicationThread;
import android.app.SyncNotedAppOp;
import android.content.AttributionSourceState;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.pm.PermissionInfo;
import android.content.pm.Signature;
import android.hardware.Camera;
import android.hardware.ICameraService;
import android.hardware.camera2.ICameraDeviceCallbacks;
import android.hardware.camera2.ICameraDeviceUser;
import android.hardware.camera2.impl.CaptureResultExtras;
import android.os.Binder;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.permission.IPermissionChecker;
import com.android.internal.app.IAppOpsAsyncNotedCallback;
import com.android.internal.app.IAppOpsCallback;
import com.android.internal.app.IAppOpsService;
import com.android.internal.pm.parsing.pkg.PackageImpl;
import com.android.internal.pm.pkg.component.ParsedAttributionImpl;
import com.gesher.server.ApkPackage;
import com.gesher.server.AppOpsService;
import com.gesher.server.CameraService;
import com.gesher.server.LegacyCamera;
import com.gesher.server.LocationManagerService;
import com.gesher.server.PackageManagerService;
import com.gesher.server.RecordingAppOp;
import com.gesher.server.StandIn;
import java.io.File;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Collection;
import java.util.List;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.Supplier;
import sun.misc.Unsafe;
import static android.app.AppOpsManager.*;
import static android.content.PermissionChecker.*;

/** AOSP Android 16 contracts, using real installed metadata, caller policy and delivery code.
 * Only APK construction and explicit Binder/native boundary fixtures are synthetic. */
public final class AppOpsContractTest {
    private static FixtureServiceContext.Scope serviceContexts;
    private static final int UID = 12772, PID = 887720;
    private static final String NAME = "fixture.appops.owner", PEER = "fixture.appops.peer";
    private static int checks;
    private static boolean binder;
    private static final Unsafe UNSAFE;
    static {
        try { Field f = Unsafe.class.getDeclaredField("theUnsafe"); f.setAccessible(true); UNSAFE = (Unsafe)f.get(null); }
        catch (Exception e) { throw new ExceptionInInitializerError(e); }
    }
    private interface Checked { void run() throws Exception; }
    private static void check(boolean condition, String message) {
        if (!condition) throw new AssertionError(message); checks++;
    }
    private static void rejects(Class<? extends Throwable> expected, Checked action) throws Exception {
        try { action.run(); }
        catch (Throwable failure) {
            if (failure instanceof InvocationTargetException wrapped) failure = wrapped.getCause();
            if (expected.isInstance(failure)) { checks++; return; }
            throw new AssertionError("Expected " + expected + ", got " + failure, failure);
        }
        throw new AssertionError("Expected " + expected.getSimpleName());
    }
    private static Class<?> type(String name) throws Exception { return Class.forName("com.gesher.server." + name); }
    private static Field field(Class<?> type, String name) throws Exception { Field f = type.getDeclaredField(name); f.setAccessible(true); return f; }
    private static Object get(Object target, String name) throws Exception { return field(target.getClass(), name).get(target); }
    private static void set(Object target, String name, Object value) throws Exception { field(target.getClass(), name).set(target, value); }
    private static Object make(Class<?> type, Class<?>[] signature, Object... args) throws Exception {
        Constructor<?> ctor = type.getDeclaredConstructor(signature); ctor.setAccessible(true); return ctor.newInstance(args);
    }
    private static Object call(Object target, String name, Class<?>[] signature, Object... args) throws Exception {
        Method method = target.getClass().getDeclaredMethod(name, signature); method.setAccessible(true); return method.invoke(target, args);
    }
    private static ApkPackage pkg(String name, int uid, byte certificate) throws Exception {
        return pkg(name, uid, certificate, 36);
    }
    private static ApkPackage pkg(String name, int uid, byte certificate, int target) throws Exception {
        PackageImpl parsed = (PackageImpl)PackageImpl.forTesting(name, "/fixture/" + name + "/base.apk");
        parsed.setEnabled(true); parsed.setTargetSdkVersion(target);
        for (String permission : List.of(Manifest.permission.CAMERA, Manifest.permission.VIBRATE,
                Manifest.permission.RECORD_AUDIO, Manifest.permission.READ_CONTACTS,
                Manifest.permission.ACCESS_COARSE_LOCATION, Manifest.permission.ACCESS_FINE_LOCATION,
                Manifest.permission.ACCESS_BACKGROUND_LOCATION, Manifest.permission.READ_EXTERNAL_STORAGE)) {
            parsed.addUsesPermission(new com.android.internal.pm.pkg.component.ParsedUsesPermissionImpl(permission, 0, java.util.Set.of()));
        }
        parsed.addAttribution(new ParsedAttributionImpl("one", 1, List.of()));
        parsed.addAttribution(new ParsedAttributionImpl("two", 2, List.of()));
        parsed.hideAsFinal();
        ApkPackage code = (ApkPackage)UNSAFE.allocateInstance(ApkPackage.class);
        set(code, "packageName", name); set(code, "parsed", parsed); set(code, "mUid", uid);
        set(code, "apkPath", "/fixture/" + name + "/base.apk"); set(code, "mDataDir", "/fixture/" + name + "/data");
        set(code, "sharedLibraries", field(type("SharedLibraryGraph"), "EMPTY").get(null));
        set(code, "mSigningIdentityChecked", true);
        set(code, "mVerifiedSignatures", new Signature[]{new Signature(new byte[]{certificate})});
        return code;
    }
    private static final class Token extends Binder {
        final List<IBinder.DeathRecipient> recipients = new ArrayList<>();
        int links;
        @Override public synchronized void linkToDeath(IBinder.DeathRecipient recipient, int flags) { links++; recipients.add(recipient); }
        @Override public synchronized boolean unlinkToDeath(IBinder.DeathRecipient recipient, int flags) { return recipients.remove(recipient); }
        void die() {
            List<IBinder.DeathRecipient> saved;
            synchronized (this) { saved = new ArrayList<>(recipients); recipients.clear(); }
            for (IBinder.DeathRecipient recipient : saved) recipient.binderDied();
        }
    }
    private static IBinder parcelTransport(IBinder target) {
        return new Binder() {
            @Override public IInterface queryLocalInterface(String name) { return null; }
            @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
                return target.transact(code, data, reply, flags);
            }
        };
    }
    private static final class Harness {
        final int uid, pid;
        final ApkPackage owner, peer;
        final PackageManagerService pm;
        final Object atm, am, process;
        final AppOpsService service;
        final IAppOpsService ops;
        final IPermissionChecker checker;
        Harness() throws Exception { this(null); }
        Harness(Integer ownerTarget, String... permissions) throws Exception {
            this(UID, PID, ownerTarget, permissions);
        }
        /** An owner whose UID and PID are this process's, for clients that use their own identity. */
        @SuppressWarnings("unchecked") Harness(int ownerUid, int ownerPid, Integer ownerTarget, String... permissions) throws Exception {
            uid = ownerUid; pid = ownerPid;
            owner = pkg(NAME, ownerUid, (byte)7); peer = pkg(PEER, ownerUid + 1, (byte)8);
            // Metadata must be final before the install reconciles the UID's
            // legacy/runtime grant basis. Mutating an installed owner is not an install.
            if (ownerTarget != null) requested(owner, ownerTarget, permissions);
            // PM boots without the fixture packages; they are installed below. A boot never
            // invents a restriction exemption once the ledger's one-time migration has run,
            // and the data directory may hold a ledger a previous process already migrated.
            pm = (PackageManagerService)make(PackageManagerService.class, new Class<?>[]{Collection.class, boolean.class}, List.of(), false);
            // This isolated PM has no remote broadcast transport; keep its production
            // publication executor and lifecycle listeners, replacing only that boundary.
            set(pm, "mPackageEventSender", (java.util.function.Consumer<Intent>)event -> { });
            atm = make(type("ActivityTaskManagerService"), new Class<?>[]{PackageManagerService.class}, pm);
            am = make(type("ActivityManagerService"), new Class<?>[]{atm.getClass(), PackageManagerService.class, type("NotificationManagerService")}, atm, pm, null);
            if (!binder) {
                // Host-only AssetManager boundary: the cached API archive has no framework-res.
                // These Android manifest definitions do not change permission decisions or ops.
                Object catalog = get(pm.permissions(), "mCatalog");
                java.util.Map<String, android.content.pm.PermissionInfo> definitions =
                        (java.util.Map<String, android.content.pm.PermissionInfo>)get(catalog, "mFramework");
                for (String name : List.of(Manifest.permission.CAMERA, Manifest.permission.VIBRATE,
                        Manifest.permission.RECORD_AUDIO, Manifest.permission.BACKGROUND_CAMERA,
                        Manifest.permission.RECORD_BACKGROUND_AUDIO, Manifest.permission.READ_CONTACTS, Manifest.permission.ANSWER_PHONE_CALLS,
                        Manifest.permission.ACCESS_COARSE_LOCATION, Manifest.permission.ACCESS_FINE_LOCATION,
                        Manifest.permission.ACCESS_BACKGROUND_LOCATION, Manifest.permission.READ_EXTERNAL_STORAGE,
                        Manifest.permission.SYSTEM_ALERT_WINDOW)) {
                    String background = name.equals(Manifest.permission.CAMERA) ? Manifest.permission.BACKGROUND_CAMERA
                            : name.equals(Manifest.permission.RECORD_AUDIO) ? Manifest.permission.RECORD_BACKGROUND_AUDIO
                            : name.equals(Manifest.permission.ACCESS_COARSE_LOCATION) || name.equals(Manifest.permission.ACCESS_FINE_LOCATION)
                                    ? Manifest.permission.ACCESS_BACKGROUND_LOCATION : null;
                    android.content.pm.PermissionInfo info = new android.content.pm.PermissionInfo(background);
                    info.name = name; info.packageName = "android";
                    info.protectionLevel = name.equals(Manifest.permission.VIBRATE) ? PermissionInfo.PROTECTION_NORMAL
                            : name.equals(Manifest.permission.BACKGROUND_CAMERA) || name.equals(Manifest.permission.RECORD_BACKGROUND_AUDIO)
                                    ? PermissionInfo.PROTECTION_INTERNAL | PermissionInfo.PROTECTION_FLAG_ROLE
                                    : PermissionInfo.PROTECTION_DANGEROUS;
                    if (name.equals(Manifest.permission.ANSWER_PHONE_CALLS)) info.protectionLevel |= PermissionInfo.PROTECTION_FLAG_RUNTIME_ONLY;
                    // The platform manifest's signature|setup|appop|installer|pre23|development.
                    if (name.equals(Manifest.permission.SYSTEM_ALERT_WINDOW)) {
                        info.protectionLevel = PermissionInfo.PROTECTION_SIGNATURE | PermissionInfo.PROTECTION_FLAG_SETUP
                                | PermissionInfo.PROTECTION_FLAG_APPOP | PermissionInfo.PROTECTION_FLAG_INSTALLER
                                | PermissionInfo.PROTECTION_FLAG_PRE23 | PermissionInfo.PROTECTION_FLAG_DEVELOPMENT;
                    }
                    if (name.equals(Manifest.permission.ACCESS_BACKGROUND_LOCATION)) info.flags = PermissionInfo.FLAG_HARD_RESTRICTED;
                    if (name.equals(Manifest.permission.READ_EXTERNAL_STORAGE)) {
                        info.flags = PermissionInfo.FLAG_SOFT_RESTRICTED | PermissionInfo.FLAG_IMMUTABLY_RESTRICTED;
                    }
                    definitions.put(name, info);
                }
                set(catalog, "mLoaded", true);
                // Native ART had the real catalog during PM construction. The host
                // boundary must perform that same production boot reconciliation now.
                call(pm.permissions(), "initializePackages", new Class<?>[0]);
            }
            // The Installer's path: AOSP's default restricted-permission allowlist
            // (SessionParams, INSTALL_ALL_WHITELIST_RESTRICTED_PERMISSIONS) recorded on the
            // installed APK, then its publication.
            for (ApkPackage installed : List.of(owner, peer)) {
                call(installed, "setRestrictedPermissionAllowlist", new Class<?>[]{Collection.class}, (Object)null);
                call(pm, "add", new Class<?>[]{ApkPackage.class}, installed);
            }
            ((java.util.concurrent.ExecutorService)get(pm, "mPackageEventExecutor")).submit(() -> { }).get(5, TimeUnit.SECONDS);
            service = pm.appOps();
            ops = binder ? IAppOpsService.Stub.asInterface(parcelTransport(StandIn.of(IAppOpsService.class, service).asBinder())) : service;
            IPermissionChecker real = (IPermissionChecker)make(type("AppOpsPermissionChecker"), new Class<?>[]{PackageManagerService.class}, pm);
            checker = binder ? IPermissionChecker.Stub.asInterface(parcelTransport(StandIn.of(IPermissionChecker.class, real).asBinder())) : real;
            process = addProcess(owner, pid, NAME);
            check(pm.appOps() == service, "The server must share one AppOps policy ledger");
        }
        /** A ready, attached process record of {@code pkg}'s UID, as an application attach makes. */
        @SuppressWarnings("unchecked") Object addProcess(ApkPackage pkg, int processPid, String processName) throws Exception {
            IApplicationThread thread = new IApplicationThread.Default() { final Binder token = new Binder(); @Override public IBinder asBinder() { return token; } };
            Object record;
            long identity = Binder.clearCallingIdentity();
            try {
                Binder.restoreCallingIdentity(((long)pkg.uid() << 32) | processPid);
                record = make(type("ActivityTaskManagerService$ProcessRecord"), new Class<?>[]{atm.getClass(), int.class, IApplicationThread.class}, atm, processPid, thread);
            } finally { Binder.restoreCallingIdentity(identity); }
            set(record, "packageName", pkg.packageName); set(record, "processName", processName); set(record, "packageCode", pkg); set(record, "ready", true);
            ((List<Object>)get(atm, "mProcesses")).add(record);
            return record;
        }
        void asApp(Checked action) throws Exception {
            long identity = Binder.clearCallingIdentity();
            try { Binder.restoreCallingIdentity(((long)uid << 32) | pid); action.run(); }
            finally { Binder.restoreCallingIdentity(identity); }
        }
        @SuppressWarnings("unchecked") void visible(boolean visible) throws Exception {
            List<Object> activities = (List<Object>)get(process, "activities");
            activities.clear();
            if (visible) {
                ActivityInfo info = new ActivityInfo(); info.packageName = NAME; info.name = NAME + ".Activity";
                Object activity = make(type("ActivityTaskManagerService$ActivityRecord"),
                        new Class<?>[]{atm.getClass(), ActivityInfo.class, Intent.class, int.class, int.class, String.class,
                            type("ActivityTaskManagerService$ActivityRecord"), String.class, int.class},
                        atm, info, new Intent(), 1, pid, NAME, null, null, 0);
                set(activity, "app", process);
                Class state = type("ActivityTaskManagerService$State");
                set(activity, "state", Enum.valueOf(state, "RESUMED")); activities.add(activity);
            }
        }
        AttributionSourceState source(ApkPackage pkg, Token token) {
            AttributionSourceState source = new AttributionSourceState(); source.uid = pkg.uid(); source.pid = -1;
            source.packageName = pkg.packageName; source.token = token; source.attributionTag = "one";
            source.next = new AttributionSourceState[0]; return source;
        }
    }
    private static SyncNotedAppOp start(IAppOpsService ops, Token token, String tag, boolean startDefault) throws Exception {
        return ops.startOperation(token, OP_VIBRATE, UID, NAME, tag, startDefault, false, null, false, 0, ATTRIBUTION_CHAIN_ID_NONE);
    }
    private static void modes(Harness h) throws Exception {
        check(h.ops.checkOperationRaw(OP_VIBRATE, UID, NAME, null) == AppOpsManager.opToDefaultMode(OP_VIBRATE), "Initial raw mode is the AOSP op default");
        check(h.ops.checkOperationRaw(OP_SCHEDULE_EXACT_ALARM, UID, NAME, null) == MODE_DEFAULT, "Exact alarm preserves its distinct default mode");
        rejects(IllegalArgumentException.class, () -> h.ops.checkOperation(OP_NONE, UID, NAME));
        rejects(IllegalArgumentException.class, () -> h.ops.setMode(OP_VIBRATE, UID, NAME, 5));
        check(h.ops.checkPackage(UID + 1, NAME) == MODE_ERRORED, "Package checks use the full installed UID");
        h.asApp(() -> rejects(SecurityException.class, () -> h.ops.setMode(OP_VIBRATE, UID, NAME, MODE_IGNORED)));
        h.asApp(() -> rejects(SecurityException.class, () -> h.ops.getPackagesForOps(null)));
        h.ops.setMode(OP_VIBRATE, UID, NAME, MODE_DEFAULT);
        check(h.ops.checkOperation(OP_VIBRATE, UID, NAME) == MODE_DEFAULT, "Explicit MODE_DEFAULT must remain explicit");
        Token token = new Token();
        check(start(h.ops, token, "one", false).getOpMode() == MODE_DEFAULT, "Default starts require startIfModeDefault");
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME), "Rejected default start has no active entry");
        check(start(h.ops, token, "one", true).getOpMode() == MODE_ALLOWED, "Accepted default start reports started allowed");
        h.ops.finishOperation(token, OP_VIBRATE, UID, NAME, "one");
        h.ops.setMode(OP_VIBRATE, UID, NAME, MODE_ALLOWED);
        h.ops.setUidMode(OP_VIBRATE, UID, MODE_IGNORED);
        check(h.ops.checkOperation(OP_VIBRATE, UID, NAME) == MODE_IGNORED, "Nondefault UID mode precedes package mode");
        h.ops.setUidMode(OP_VIBRATE, UID, MODE_ALLOWED);
        h.ops.setMode(OP_WRITE_ICC_SMS, UID, NAME, MODE_ERRORED);
        check(h.ops.checkOperationRaw(OP_WRITE_SMS, UID, NAME, null) == MODE_ERRORED, "Non-runtime aliases share the AOSP switch mode");
        h.ops.setMode(OP_WRITE_SMS, UID, NAME, AppOpsManager.opToDefaultMode(OP_WRITE_SMS));
        check(h.ops.checkOperationForDevice(OP_VIBRATE, UID, NAME, null, 42) == MODE_IGNORED, "Unknown virtual devices are unavailable");
        check(h.service.setUidModeIfCurrent(OP_SCHEDULE_EXACT_ALARM, h.owner, MODE_ALLOWED), "Current package generation may commit a special access decision");
        ApkPackage otherGeneration = pkg(NAME, UID, (byte)7);
        check(!h.service.setUidModeIfCurrent(OP_SCHEDULE_EXACT_ALARM, otherGeneration, MODE_ERRORED), "Obsolete package generation cannot commit a decision");
        check(h.service.checkRawMode(OP_SCHEDULE_EXACT_ALARM, UID, NAME) == MODE_ALLOWED, "Rejected generation leaves the prior decision intact");
        h.ops.setUidMode(OP_SCHEDULE_EXACT_ALARM, UID, MODE_DEFAULT);
        runtimePermissions(h);
    }
    private static void drain(Harness h) throws Exception {
        ((java.util.concurrent.ScheduledThreadPoolExecutor)get(h.service, "mEvents"))
                .submit(() -> { }).get(5, TimeUnit.SECONDS);
    }
    private static void fixedModeRefreshCost(Harness h) throws Exception {
        drain(h);
        Supplier<?> source = (Supplier<?>)get(h.service, "mStateSource");
        AtomicInteger scans = new AtomicInteger();
        set(h.service, "mStateSource", (Supplier<?>)() -> { scans.incrementAndGet(); return source.get(); });
        try {
            for (int mode : new int[]{MODE_ALLOWED, MODE_IGNORED, MODE_DEFAULT, MODE_ERRORED}) {
                h.ops.setMode(OP_VIBRATE, UID, NAME, mode); drain(h); scans.set(0);
                for (int i = 0; i < 1000; i++) {
                    if (h.ops.checkOperation(OP_VIBRATE, UID, NAME) != mode) throw new AssertionError("Fixed operation mode changed");
                }
                check(scans.get() == 0, "1000 fixed-mode checks must not rebuild global process/activity/service state: " + scans.get());
            }
            h.ops.setMode(OP_VIBRATE, UID, NAME, MODE_FOREGROUND); drain(h); scans.set(0);
            check(h.ops.checkOperation(OP_VIBRATE, UID, NAME) == MODE_IGNORED && scans.get() == 1,
                    "Foreground checks still refresh actual lifecycle state before evaluating access");
            h.ops.setMode(OP_VIBRATE, UID, NAME, MODE_ALLOWED); drain(h); scans.set(0);
            h.ops.noteOperation(OP_VIBRATE, UID, NAME, null, false, null, false);
            check(scans.get() == 1, "Fixed-mode notes still refresh the UID state used for access history");
            Token token = new Token();
            start(h.ops, token, "one", false);
            check(scans.get() == 2, "Fixed-mode starts still refresh the UID state used for operation history");
            h.ops.finishOperation(token, OP_VIBRATE, UID, NAME, "one");
        } finally {
            set(h.service, "mStateSource", source);
            h.ops.setMode(OP_VIBRATE, UID, NAME, AppOpsManager.opToDefaultMode(OP_VIBRATE));
        }
    }
    private static void flags(Harness h, String permission, int mask, int values) {
        h.pm.permissions().updatePermissionFlags(NAME, permission, mask, values, true, "default:0", 0);
    }
    private static void runtimePermissions(Harness h) throws Exception {
        String[] permissions = {Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO, Manifest.permission.READ_CONTACTS};
        int[] operations = {OP_CAMERA, OP_RECORD_AUDIO, OP_READ_CONTACTS};
        for (int i = 0; i < permissions.length; i++) {
            String permission = permissions[i]; int op = operations[i];
            h.pm.permissions().revokeRuntimePermission(NAME, permission, "default:0", 0, "runtime contract");
            check(h.ops.checkOperationRaw(op, UID, NAME, null) == MODE_IGNORED, "A revoked runtime permission has ignored raw AppOps");
            h.ops.setMode(op, UID, NAME, MODE_ALLOWED);
            h.ops.setUidMode(op, UID, MODE_ALLOWED);
            check(h.pm.permissions().checkPermission(NAME, permission) == PackageManager.PERMISSION_DENIED
                    && h.ops.checkOperationRaw(op, UID, NAME, null) == MODE_IGNORED,
                    "Neither runtime AppOps setter can grant a denied permission");
            h.pm.permissions().grantRuntimePermission(NAME, permission, "default:0", 0);
            check(h.ops.checkOperationRaw(op, UID, NAME, null) == (op == OP_READ_CONTACTS ? MODE_ALLOWED : MODE_FOREGROUND),
                    "Runtime modes use the real foreground/background permission metadata");
            h.ops.setMode(op, UID, NAME, MODE_ERRORED);
            check(h.ops.checkOperationRaw(op, UID, NAME, null) == (op == OP_READ_CONTACTS ? MODE_ALLOWED : MODE_FOREGROUND),
                    "Android 16 ignores independent package modes for runtime operations");
        }
        h.asApp(() -> rejects(SecurityException.class, () -> flags(h, Manifest.permission.CAMERA,
                PackageManager.FLAG_PERMISSION_REVOKED_COMPAT, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT)));
        rejects(IllegalArgumentException.class, () -> h.pm.permissions().updatePermissionFlags(NAME,
                Manifest.permission.CAMERA, 0, 0, true, "unavailable:1", 0));
        drain(h);
        Watcher watcher = new Watcher(); h.service.startWatchingMode(OP_CAMERA, NAME, watcher);
        h.ops.setUidMode(OP_CAMERA, UID, MODE_ERRORED); awaitCount(watcher.calls, 1);
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED
                && h.ops.checkOperationRaw(OP_CAMERA, UID, NAME, null) == MODE_IGNORED,
                "The UID runtime setter changes compatibility flags, not the binary grant or an arbitrary mode");
        check((h.pm.permissions().getPermissionFlags(NAME, Manifest.permission.CAMERA, "default:0", 0)
                & PackageManager.FLAG_PERMISSION_REVOKED_COMPAT) != 0, "Compatibility revocation is observable permission state");
        h.ops.setUidMode(OP_CAMERA, UID, MODE_ALLOWED); awaitCount(watcher.calls, 2);
        check(h.ops.checkOperationRaw(OP_CAMERA, UID, NAME, null) == MODE_FOREGROUND,
                "Allow clears compatibility revocation without inventing background access");
        h.ops.setMode(OP_CAMERA, UID, NAME, MODE_IGNORED); drain(h);
        check(watcher.calls.get() == 2, "An ignored package setter does not notify a policy change");
        flags(h, Manifest.permission.CAMERA, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT,
                PackageManager.FLAG_PERMISSION_REVOKED_COMPAT); awaitCount(watcher.calls, 3);
        flags(h, Manifest.permission.CAMERA, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT, 0); awaitCount(watcher.calls, 4);
        h.service.stopWatchingMode(watcher);
        var uidOps = h.ops.getUidOps(UID, new int[]{OP_CAMERA});
        check(uidOps != null && uidOps.get(0).getOps().get(0).getMode() == MODE_FOREGROUND,
                "UID mode statistics include computed nondefault runtime modes");

        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.ACCESS_FINE_LOCATION, "default:0", 0);
        check(h.ops.checkOperationRaw(OP_FINE_LOCATION, UID, NAME, null) == MODE_FOREGROUND
                && h.ops.checkOperationRaw(OP_COARSE_LOCATION, UID, NAME, null) == MODE_FOREGROUND,
                "A fuller location grant supplies coarse AppOps without fabricating a separate grant");
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED,
                "Permission and AppOps queries share the fuller-permission relationship");
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.ACCESS_COARSE_LOCATION, "default:0", 0);
        check(h.ops.checkOperationRaw(OP_GPS, UID, NAME, null) == MODE_FOREGROUND,
                "Runtime switch aliases use the permission-derived mode");
        int exempt = PackageManager.FLAGS_PERMISSION_RESTRICTION_ANY_EXEMPT, apply = PackageManager.FLAG_PERMISSION_APPLY_RESTRICTION;
        check((h.pm.permissions().getPermissionFlags(NAME, Manifest.permission.ACCESS_BACKGROUND_LOCATION, "default:0", 0)
                & (exempt | apply)) == PackageManager.FLAG_PERMISSION_RESTRICTION_INSTALLER_EXEMPT,
                "An install records AOSP's default installer exemption instead of APPLY_RESTRICTION");
        // An install that opted out of the restricted-permission allowlist.
        flags(h, Manifest.permission.ACCESS_BACKGROUND_LOCATION, exempt | apply, apply);
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.ACCESS_BACKGROUND_LOCATION, "default:0", 0);
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.ACCESS_BACKGROUND_LOCATION) == PackageManager.PERMISSION_DENIED,
                "A hard-restricted permission is not granted before its restriction is removed");
        flags(h, Manifest.permission.ACCESS_BACKGROUND_LOCATION,
                PackageManager.FLAG_PERMISSION_APPLY_RESTRICTION | PackageManager.FLAG_PERMISSION_RESTRICTION_SYSTEM_EXEMPT,
                PackageManager.FLAG_PERMISSION_RESTRICTION_SYSTEM_EXEMPT);
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.ACCESS_BACKGROUND_LOCATION, "default:0", 0);
        check(h.ops.checkOperationRaw(OP_FINE_LOCATION, UID, NAME, null) == MODE_ALLOWED,
                "A real background permission grant permits background location");
        h.ops.setUidMode(OP_FINE_LOCATION, UID, MODE_FOREGROUND);
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.ACCESS_BACKGROUND_LOCATION) == PackageManager.PERMISSION_GRANTED
                && h.ops.checkOperationRaw(OP_FINE_LOCATION, UID, NAME, null) == MODE_FOREGROUND,
                "The foreground UID setter preserves grants and revokes only background AppOps compatibility");
        check((h.pm.permissions().getPermissionFlags(NAME, Manifest.permission.ACCESS_BACKGROUND_LOCATION, "default:0", 0)
                & PackageManager.FLAG_PERMISSION_REVOKED_COMPAT) != 0, "Background compatibility flags belong to the background permission");
        h.ops.setUidMode(OP_FINE_LOCATION, UID, MODE_ALLOWED);
        check(h.ops.checkOperationRaw(OP_FINE_LOCATION, UID, NAME, null) == MODE_ALLOWED, "Clearing compatibility restores the existing background grant");
        h.pm.permissions().revokeRuntimePermission(NAME, Manifest.permission.ACCESS_BACKGROUND_LOCATION, "default:0", 0, "foreground only");
        check(h.ops.checkOperationRaw(OP_FINE_LOCATION, UID, NAME, null) == MODE_FOREGROUND, "Background revocation immediately changes raw location policy");

        flags(h, Manifest.permission.READ_EXTERNAL_STORAGE, PackageManager.FLAG_PERMISSION_APPLY_RESTRICTION, 0);
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.READ_EXTERNAL_STORAGE, "default:0", 0);
        flags(h, Manifest.permission.READ_EXTERNAL_STORAGE, PackageManager.FLAG_PERMISSION_APPLY_RESTRICTION,
                PackageManager.FLAG_PERMISSION_APPLY_RESTRICTION);
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.READ_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED
                && h.ops.checkOperationRaw(OP_READ_EXTERNAL_STORAGE, UID, NAME, null) == MODE_ALLOWED,
                "From target Q a soft restriction keeps the storage AppOp (AOSP SoftRestrictedPermissionPolicy)");
        // A pre-Q UID without an exemption holds the grant without its AppOp; an exemption restores it.
        ApkPackage older = pkg("fixture.appops.storage.older", UID + 3, (byte)7, 28);
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, older);
        h.pm.permissions().updatePermissionFlags(older.packageName, Manifest.permission.READ_EXTERNAL_STORAGE,
                exempt | apply, apply, true, "default:0", 0);
        h.pm.permissions().grantRuntimePermission(older.packageName, Manifest.permission.READ_EXTERNAL_STORAGE, "default:0", 0);
        check(h.pm.permissions().checkPermission(older.packageName, Manifest.permission.READ_EXTERNAL_STORAGE) == PackageManager.PERMISSION_DENIED
                && h.ops.checkOperationRaw(OP_READ_EXTERNAL_STORAGE, older.uid(), older.packageName, null) == MODE_IGNORED,
                "A restricted pre-Q UID cannot be granted storage or its AppOp");
        h.pm.permissions().updatePermissionFlags(older.packageName, Manifest.permission.READ_EXTERNAL_STORAGE,
                exempt | apply, PackageManager.FLAG_PERMISSION_RESTRICTION_INSTALLER_EXEMPT, true, "default:0", 0);
        h.pm.permissions().grantRuntimePermission(older.packageName, Manifest.permission.READ_EXTERNAL_STORAGE, "default:0", 0);
        check(h.pm.permissions().checkPermission(older.packageName, Manifest.permission.READ_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED
                && h.ops.checkOperationRaw(OP_READ_EXTERNAL_STORAGE, older.uid(), older.packageName, null) == MODE_ALLOWED,
                "An allowlisted pre-Q UID holds storage with its AppOp");
        h.pm.permissions().forgetPackage(older.packageName);
        call(h.pm, "remove", new Class<?>[]{String.class}, older.packageName);

        ApkPackage shared = pkg("fixture.appops.shared", UID, (byte)7);
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, shared);
        h.pm.permissions().revokeRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0, "shared UID");
        check(h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, shared.packageName, null) == MODE_IGNORED,
                "Runtime AppOps revocation is shared by the whole admitted UID");
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0);
        check(h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, shared.packageName, null) == MODE_ALLOWED,
                "A shared sibling observes the same granted runtime AppOps state");
        flags(h, Manifest.permission.READ_CONTACTS, PackageManager.FLAG_PERMISSION_SYSTEM_FIXED,
                PackageManager.FLAG_PERMISSION_SYSTEM_FIXED);
        h.pm.permissions().revokeRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0, "fixed grant");
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_GRANTED,
                "Runtime grant mutation preserves the system-fixed permission flag");
        flags(h, Manifest.permission.READ_CONTACTS, PackageManager.FLAG_PERMISSION_SYSTEM_FIXED, 0);
        call(h.pm, "remove", new Class<?>[]{String.class}, shared.packageName);

        ApkPackage legacy = pkg("fixture.appops.legacy", UID + 2, (byte)7, 22);
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, legacy);
        // Admitted with AOSP's default installer allowlist. Like AOSP restorePermissionState, a
        // legacy app holds its restricted permissions too, with REVIEW_REQUIRED; their AppOps
        // stay withheld until that review is cleared (Gesher has no review screen).
        int review = PackageManager.FLAG_PERMISSION_REVIEW_REQUIRED;
        check(h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.ACCESS_BACKGROUND_LOCATION)
                        == PackageManager.PERMISSION_GRANTED
                && (h.pm.permissions().getPermissionFlags(legacy.packageName, Manifest.permission.ACCESS_BACKGROUND_LOCATION,
                        "default:0", 0) & (exempt | apply | review)) == (PackageManager.FLAG_PERMISSION_RESTRICTION_INSTALLER_EXEMPT | review)
                && h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.READ_EXTERNAL_STORAGE)
                        == PackageManager.PERMISSION_GRANTED
                && h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.ACCESS_FINE_LOCATION)
                        == PackageManager.PERMISSION_GRANTED,
                "A legacy app lost its compatibility grants or the review of its restricted permissions");
        check(h.ops.checkOperationRaw(OP_FINE_LOCATION, legacy.uid(), legacy.packageName, null) == MODE_FOREGROUND
                && h.ops.checkOperationRaw(OP_READ_EXTERNAL_STORAGE, legacy.uid(), legacy.packageName, null) == MODE_IGNORED,
                "An installer exemption gave a legacy app's unreviewed restricted permissions their AppOps");
        h.pm.permissions().revokeRuntimePermission(legacy.packageName, Manifest.permission.CAMERA, "default:0", 0, "legacy contract");
        check(h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED,
                "Legacy runtime permission grants cannot be revoked as modern binary grants");
        h.ops.setUidMode(OP_CAMERA, legacy.uid(), MODE_IGNORED);
        check(h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED
                && h.ops.checkOperationRaw(OP_CAMERA, legacy.uid(), legacy.packageName, null) == MODE_IGNORED,
                "Legacy denial uses compatibility flags and preserves hard versus soft denial");
        h.ops.setUidMode(OP_CAMERA, legacy.uid(), MODE_ALLOWED);
        check(h.ops.checkOperationRaw(OP_CAMERA, legacy.uid(), legacy.packageName, null) == MODE_FOREGROUND,
                "Legacy compatibility restoration still requires real background permission");
        h.pm.permissions().forgetPackage(legacy.packageName);
        call(h.pm, "remove", new Class<?>[]{String.class}, legacy.packageName);
        drain(h);
    }
    private static void unavailableDevices(Harness h) throws Exception {
        AtomicInteger noted = new AtomicInteger(), started = new AtomicInteger();
        Token notedToken = new Token(), startedToken = new Token(), client = new Token();
        var notedCallback = new com.android.internal.app.IAppOpsNotedCallback.Default() {
            @Override public IBinder asBinder() { return notedToken; }
            @Override public void opNoted(int op, int uid, String name, String tag, int device, int flags, int mode) { noted.incrementAndGet(); }
        };
        var startedCallback = new com.android.internal.app.IAppOpsStartedCallback.Default() {
            @Override public IBinder asBinder() { return startedToken; }
            @Override public void opStarted(int op, int uid, String name, String tag, int device, int flags,
                    int mode, int type, int attributionFlags, int chain) { started.incrementAndGet(); }
        };
        h.service.startWatchingNoted(new int[]{OP_PLAY_AUDIO}, notedCallback);
        h.service.startWatchingStarted(new int[]{OP_PLAY_AUDIO}, startedCallback);
        int histories = ((java.util.Map<?, ?>)get(h.service, "mHistory")).size();
        int clients = ((java.util.Map<?, ?>)get(h.service, "mClients")).size();
        check(h.ops.getOpsForPackage(UID, NAME, new int[]{OP_PLAY_AUDIO}) == null, "Unavailable-device probe starts without operation accounting");
        for (int device : new int[]{1, 42, -1, Integer.MAX_VALUE}) {
            check(h.ops.noteOperationForDevice(OP_PLAY_AUDIO, UID, NAME, "one", device, true, "device contract", true)
                    .getOpMode() == MODE_IGNORED, "Unavailable device note returns ignored");
            check(h.ops.startOperationForDevice(client, OP_PLAY_AUDIO, UID, NAME, "one", device,
                    false, true, "device contract", true, 0, -1).getOpMode() == MODE_IGNORED,
                    "Unavailable device start returns ignored");
            h.ops.finishOperationForDevice(client, OP_PLAY_AUDIO, UID, NAME, "one", device);
        }
        for (boolean invalidProxy : new boolean[]{false, true}) {
            AttributionSourceState source = h.source(h.owner, client);
            AttributionSourceState receiver = h.source(h.peer, new Token());
            source.next = new AttributionSourceState[]{receiver};
            (invalidProxy ? source : receiver).deviceId = 1;
            check(h.ops.noteProxyOperationWithState(OP_PLAY_AUDIO, source, true, "device proxy", true, false)
                    .getOpMode() == MODE_IGNORED, "An unavailable proxy participant is rejected before noting either side");
            check(h.ops.startProxyOperationWithState(client, OP_PLAY_AUDIO, source, false, true,
                    "device proxy", true, false, 0, 0, -1).getOpMode() == MODE_IGNORED,
                    "An unavailable proxy participant is rejected before starting either side");
        }
        Token deliveryToken = new Token();
        AttributionSourceState source = h.source(h.owner, deliveryToken); source.deviceId = 1;
        h.asApp(() -> check(h.checker.checkOp(OP_PLAY_AUDIO, source, "device delivery", true, true) == PERMISSION_SOFT_DENIED,
                "PermissionChecker rejects unavailable-device delivery before owning resources"));
        h.asApp(() -> rejects(SecurityException.class, () -> h.ops.noteOperationForDevice(OP_PLAY_AUDIO,
                UID + 1, PEER, null, 1, false, null, false)));
        rejects(IllegalArgumentException.class, () -> h.ops.noteOperationForDevice(OP_NONE, UID, NAME,
                null, 1, false, null, false));
        drain(h);
        check(noted.get() == 0 && started.get() == 0, "Unavailable devices do not dispatch note or start observers");
        check(client.links == 0 && deliveryToken.links == 0, "Unavailable devices never acquire AppOps or delivery death recipients");
        check(((java.util.Map<?, ?>)get(h.service, "mHistory")).size() == histories
                && ((java.util.Map<?, ?>)get(h.service, "mClients")).size() == clients,
                "Unavailable devices leave history and live-client resources unchanged");
        check(h.ops.getOpsForPackage(UID, NAME, new int[]{OP_PLAY_AUDIO}) == null
                && h.ops.getOpsForPackage(UID + 1, PEER, new int[]{OP_PLAY_AUDIO}) == null,
                "Rejected device calls do not create a queryable record on either proxy participant");
        check(h.ops.extractAsyncOps(NAME) == null, "Unavailable devices do not enqueue asynchronous notes");
        h.service.stopWatchingNoted(notedCallback); h.service.stopWatchingStarted(startedCallback);
        check(notedToken.recipients.isEmpty() && startedToken.recipients.isEmpty(), "Device-test observers release their registration resources");
    }
    private static void lifetimes(Harness h) throws Exception {
        unavailableDevices(h);
        Token first = new Token(), second = new Token();
        h.asApp(() -> {
            check(start(h.ops, first, "one", false).getOpMode() == MODE_ALLOWED, "Normal initial-allowed starts need no default flag");
            start(h.ops, first, "one", false); start(h.ops, first, "two", false);
        });
        check(first.recipients.size() == 1, "Nested and attributed starts share one client death registration");
        h.ops.finishOperation(second, OP_VIBRATE, UID, NAME, "one");
        h.ops.finishOperation(first, OP_VIBRATE, UID, NAME, "two");
        h.ops.finishOperation(first, OP_VIBRATE, UID, NAME, "one");
        check(h.ops.isOperationActive(OP_VIBRATE, UID, NAME), "Only matching token/tag nesting is decremented");
        h.ops.finishOperation(first, OP_VIBRATE, UID, NAME, "one");
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME), "Final balanced finish ends activity");
        check(first.recipients.isEmpty(), "An empty client releases its death registration");
        start(h.ops, first, "one", false); start(h.ops, second, "one", false); first.die();
        check(h.ops.isOperationActive(OP_VIBRATE, UID, NAME), "Client death preserves another client's operation");
        second.die(); check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME), "Last client death retires the operation");
        var packages = h.ops.getPackagesForOps(new int[]{OP_VIBRATE});
        check(packages != null && packages.stream().anyMatch(p -> p.getUid() == UID && NAME.equals(p.getPackageName())), "Statistics report actual package UIDs");
        var entries = h.ops.getOpsForPackage(UID, NAME, new int[]{OP_VIBRATE});
        check(entries.get(0).getOps().get(0).getAttributedOpEntries().containsKey("two"), "Operation statistics retain declared attribution tags");
    }
    private static final class Watcher extends IAppOpsCallback.Default {
        final Token token = new Token(); final AtomicInteger calls = new AtomicInteger();
        @Override public IBinder asBinder() { return token; }
        @Override public void opChanged(int op, int uid, String pkg, String device) { calls.incrementAndGet(); }
    }
    private static void awaitCount(AtomicInteger count, int expected) throws Exception {
        long end = System.nanoTime() + TimeUnit.SECONDS.toNanos(3);
        while (count.get() < expected && System.nanoTime() < end) Thread.sleep(5);
        check(count.get() == expected, "Expected " + expected + " callbacks, got " + count.get());
    }
    private static void watchers(Harness h) throws Exception {
        Watcher watcher = new Watcher();
        // Callback Binder stubs are generated in production. A local callback fixture exercises
        // exact registration identity and death accounting without claiming a remote callback.
        h.service.startWatchingMode(OP_VIBRATE, NAME, watcher); h.service.startWatchingMode(OP_VIBRATE, NAME, watcher);
        check(watcher.token.recipients.size() == 1, "Repeated watch registration has one death recipient");
        h.ops.setMode(OP_VIBRATE, UID, NAME, MODE_IGNORED); awaitCount(watcher.calls, 1);
        h.ops.resetAllModes(0, NAME); awaitCount(watcher.calls, 2);
        h.service.stopWatchingMode(watcher); check(watcher.token.recipients.isEmpty(), "Unwatch releases the death recipient");
    }
    private static void watcherAdmission(Harness h) throws Exception {
        Token activeToken = new Token(), startedToken = new Token(), notedToken = new Token();
        AtomicInteger active = new AtomicInteger(), started = new AtomicInteger(), noted = new AtomicInteger();
        var activeCallback = new com.android.internal.app.IAppOpsActiveCallback.Default() {
            @Override public IBinder asBinder() { return activeToken; }
            @Override public void opActiveChanged(int op, int uid, String name, String tag, int device,
                    boolean running, int attributionFlags, int chain) { active.incrementAndGet(); }
        };
        var startedCallback = new com.android.internal.app.IAppOpsStartedCallback.Default() {
            @Override public IBinder asBinder() { return startedToken; }
            @Override public void opStarted(int op, int uid, String name, String tag, int device, int flags,
                    int mode, int type, int attributionFlags, int chain) { started.incrementAndGet(); }
        };
        var notedCallback = new com.android.internal.app.IAppOpsNotedCallback.Default() {
            @Override public IBinder asBinder() { return notedToken; }
            @Override public void opNoted(int op, int uid, String name, String tag, int device, int flags,
                    int mode) { noted.incrementAndGet(); }
        };
        for (int[] invalid : new int[][]{null, new int[0]}) {
            rejects(IllegalArgumentException.class, () -> h.service.startWatchingStarted(invalid, startedCallback));
            rejects(IllegalArgumentException.class, () -> h.service.startWatchingNoted(invalid, notedCallback));
        }
        rejects(NullPointerException.class, () -> h.ops.stopWatchingStarted(null));
        rejects(NullPointerException.class, () -> h.ops.stopWatchingNoted(null));
        h.ops.startWatchingActive(new int[]{OP_VIBRATE}, null);
        h.ops.stopWatchingActive(null);
        h.service.startWatchingActive(new int[0], activeCallback);
        check(activeToken.links == 0 && startedToken.links == 0 && notedToken.links == 0,
                "No callback or death registration is created for an empty operation set");

        int[] ops = {OP_VIBRATE};
        h.service.startWatchingActive(ops, activeCallback);
        h.service.startWatchingStarted(ops, startedCallback);
        h.service.startWatchingNoted(ops, notedCallback);
        Token client = new Token();
        try {
            check(start(h.ops, client, "one", false).getOpMode() == MODE_ALLOWED, "Valid start for admitted callbacks");
            check(h.ops.noteOperation(OP_VIBRATE, UID, NAME, "one", false, null, false).getOpMode() == MODE_ALLOWED,
                    "Valid note for admitted callbacks");
            h.ops.finishOperation(client, OP_VIBRATE, UID, NAME, "one");
            drain(h);
            check(active.get() == 2 && started.get() == 1 && noted.get() == 1,
                    "Admitted watchers receive one start and note plus both active transitions");
        } finally {
            h.service.stopWatchingActive(activeCallback);
            h.service.stopWatchingStarted(startedCallback);
            h.service.stopWatchingNoted(notedCallback);
            client.die();
        }
        check(activeToken.recipients.isEmpty() && startedToken.recipients.isEmpty() && notedToken.recipients.isEmpty(),
                "Stopping valid watchers releases their death registrations");
    }
    private static final class AsyncWatcher extends IAppOpsAsyncNotedCallback.Default {
        final Token token = new Token();
        final List<String> messages = new ArrayList<>();
        boolean fail;
        @Override public IBinder asBinder() { return token; }
        @Override public void opNoted(AsyncNotedAppOp event) throws RemoteException {
            if (fail) throw new RemoteException("fixture delivery failure");
            messages.add(event.getMessage());
        }
    }

    private static void requireAsync(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    private static void asyncNote(Harness h, String message) throws Exception {
        requireAsync(h.ops.noteOperation(OP_VIBRATE, UID, NAME, "one", true, message, false)
                .getOpMode() == MODE_ALLOWED, "Async note must use an allowed real operation");
    }

    private static void asyncWatchers(Harness h) throws Exception {
        // Earlier sections act as an untrusted proxy for the peer, which AOSP reports to the
        // proxy as its own asynchronous note; those notes are not this section's subject.
        drain(h); h.ops.extractAsyncOps(NAME);
        // Callbacks use local test endpoints. Notes and extraction retain the fixture's
        // normal service transport (generated Binder on ART).
        AsyncWatcher first = new AsyncWatcher(), last = new AsyncWatcher();
        h.service.startWatchingAsyncNoted(NAME, first);
        h.service.startWatchingAsyncNoted(NAME, last);
        h.service.stopWatchingAsyncNoted(NAME, first);
        asyncNote(h, "surviving watcher");
        drain(h);
        requireAsync(first.token.recipients.isEmpty() && first.messages.isEmpty()
                && last.messages.equals(List.of("surviving watcher")),
                "Removing one watcher must keep delivering only to the live watcher");

        last.fail = true;
        asyncNote(h, "while monitored");
        drain(h);
        h.service.stopWatchingAsyncNoted(NAME, last);
        asyncNote(h, "after stop");
        drain(h);
        List<AsyncNotedAppOp> pending = h.ops.extractAsyncOps(NAME);
        requireAsync(last.token.recipients.isEmpty() && pending != null && pending.size() == 2
                && "while monitored".equals(pending.get(0).getMessage())
                && "after stop".equals(pending.get(1).getMessage()),
                "Android keeps a failed delivery and a note made without an observer, in order");
        requireAsync(h.ops.extractAsyncOps(NAME) == null, "Extraction hands each kept note over once");

        // AppOpsService.MAX_UNFORWARDED_OPS: only the newest ten notes wait for an observer.
        for (int i = 0; i < 12; i++) asyncNote(h, "unobserved " + i);
        drain(h);
        List<AsyncNotedAppOp> capped = h.ops.extractAsyncOps(NAME);
        requireAsync(capped != null && capped.size() == 10
                && "unobserved 2".equals(capped.get(0).getMessage())
                && "unobserved 11".equals(capped.get(9).getMessage()),
                "Unforwarded notes must keep the newest ten in order");

        // The next registration (AppOpsManager.setOnOpNotedCallback) extracts the backlog
        // and then receives new notes directly.
        asyncNote(h, "before registration");
        drain(h);
        AsyncWatcher next = new AsyncWatcher();
        h.service.startWatchingAsyncNoted(NAME, next);
        List<AsyncNotedAppOp> backlog = h.ops.extractAsyncOps(NAME);
        asyncNote(h, "after registration");
        drain(h);
        requireAsync(backlog != null && backlog.size() == 1
                && "before registration".equals(backlog.get(0).getMessage())
                && next.messages.equals(List.of("after registration")),
                "A new observer must extract the earlier note and receive later ones");
        h.service.stopWatchingAsyncNoted(NAME, next);

        AsyncWatcher dying = new AsyncWatcher();
        h.service.startWatchingAsyncNoted(NAME, dying);
        dying.token.die();
        asyncNote(h, "after death");
        drain(h);
        List<AsyncNotedAppOp> afterDeath = h.ops.extractAsyncOps(NAME);
        requireAsync(dying.messages.isEmpty() && afterDeath != null && afterDeath.size() == 1
                && "after death".equals(afterDeath.get(0).getMessage()),
                "Death of the final callback retires the subscription and keeps later notes");

        // Pause the event executor, change the installed generation and register
        // its observer before allowing the old generation's queued event to run.
        AsyncWatcher old = new AsyncWatcher(), replacement = new AsyncWatcher();
        h.service.startWatchingAsyncNoted(NAME, old);
        old.fail = true;
        asyncNote(h, "old backlog");
        drain(h);
        old.fail = false;
        java.util.concurrent.CountDownLatch entered = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.CountDownLatch release = new java.util.concurrent.CountDownLatch(1);
        var executor = (java.util.concurrent.ScheduledThreadPoolExecutor)get(h.service, "mEvents");
        var blocker = executor.submit(() -> {
            entered.countDown();
            if (!release.await(5, TimeUnit.SECONDS)) throw new AssertionError("Async note fixture timed out");
            return null;
        });
        try {
            requireAsync(entered.await(5, TimeUnit.SECONDS), "Could not pause the event executor");
            asyncNote(h, "old queued note");
            ApkPackage replacementCode = pkg(NAME, UID, (byte)7);
            call(replacementCode, "setRestrictedPermissionAllowlist",
                    new Class<?>[]{Collection.class}, (Object)null);
            call(h.pm, "add", new Class<?>[]{ApkPackage.class}, replacementCode);
            requireAsync(h.pm.get(NAME) == replacementCode
                    && h.ops.extractAsyncOps(NAME) == null,
                    "The new generation must not inherit undelivered notes even before registering");
            h.asApp(() -> {
                try {
                    h.service.startWatchingAsyncNoted(NAME, new AsyncWatcher());
                    throw new AssertionError("The old process registered as the replacement's observer");
                } catch (SecurityException expected) { }
            });
            h.service.startWatchingAsyncNoted(NAME, replacement);
            asyncNote(h, "new queued note");
        } finally {
            release.countDown();
        }
        blocker.get(5, TimeUnit.SECONDS);
        drain(h);
        requireAsync(replacement.messages.equals(List.of("new queued note")) && old.messages.isEmpty(),
                "An async note scheduled for the old generation must not reach the replacement");
        h.service.stopWatchingAsyncNoted(NAME, replacement);

        // A note from a new generation can be queued before the package-change callback
        // retires the old generation's subscription list; the new generation must never
        // attach to that list.
        // State left by that race: the backlog owner is the current generation while the
        // subscription list is still a replaced generation's (built with the service's own
        // list class). Neither delivery nor a new registration may use that list.
        ApkPackage current = h.pm.get(NAME);
        ApkPackage retired = pkg(NAME, UID, (byte)7);
        Class<?> listType = type("AppOpsService$AsyncNotedCallbacks");
        java.lang.reflect.Constructor<?> listConstructor =
                listType.getDeclaredConstructor(AppOpsService.class, ApkPackage.class);
        listConstructor.setAccessible(true);
        @SuppressWarnings("unchecked")
        android.os.RemoteCallbackList<IAppOpsAsyncNotedCallback> staleList =
                (android.os.RemoteCallbackList<IAppOpsAsyncNotedCallback>) listConstructor.newInstance(h.service, retired);
        AsyncWatcher before = new AsyncWatcher(), after = new AsyncWatcher();
        staleList.register(before);
        Object lock = get(h.service, "mLock");
        synchronized (lock) {
            @SuppressWarnings("unchecked") java.util.Map<String, Object> async = (java.util.Map<String, Object>) get(h.service, "mAsync");
            @SuppressWarnings("unchecked") java.util.Map<String, ApkPackage> owners = (java.util.Map<String, ApkPackage>) get(h.service, "mAsyncOwners");
            async.put(NAME, staleList);
            owners.put(NAME, current);
        }
        asyncNote(h, "current generation with a stale list");
        drain(h);
        h.service.startWatchingAsyncNoted(NAME, after);
        List<AsyncNotedAppOp> early = h.ops.extractAsyncOps(NAME);
        asyncNote(h, "current generation after registration");
        drain(h);
        requireAsync(before.messages.isEmpty() && staleList.getRegisteredCallbackCount() == 0
                        && after.messages.equals(List.of("current generation after registration"))
                        && early != null && early.size() == 1
                        && "current generation with a stale list".equals(early.get(0).getMessage()),
                "The current generation used a replaced generation's async subscription list");
        h.service.stopWatchingAsyncNoted(NAME, after);
        System.out.println("AppOps async watcher lifecycle contracts passed");
    }

    @SuppressWarnings("unchecked")
    private static void foreground(Harness h) throws Exception {
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.CAMERA, "default:0", 0);
        check(h.ops.checkOperationRaw(OP_CAMERA, UID, NAME, null) == MODE_FOREGROUND,
                "The manifest background permission produces foreground-only camera access");
        check(h.ops.checkOperation(OP_CAMERA, UID, NAME) == MODE_IGNORED, "A cached registered process has no camera foreground capability");
        h.visible(true);
        Object launching = ((List<?>) get(h.process, "activities")).get(0);
        Object launchingState = field(type("ActivityTaskManagerService$State"), "LAUNCHING").get(null);
        set(launching, "state", launchingState);
        set(launching, "launchingPaused", true);
        List<Object> activities = (List<Object>) get(h.atm, "mActivities");
        activities.add(launching);
        try {
            check(h.ops.checkOperation(OP_CAMERA, UID, NAME) == MODE_IGNORED,
                    "An activity launching paused does not contribute camera foreground capability");
            set(launching, "launchingPaused", false);
            check(h.ops.checkOperation(OP_CAMERA, UID, NAME) == MODE_ALLOWED,
                    "A visible activity can open the camera from onCreate before resume acknowledgement");
        } finally {
            activities.remove(launching);
        }
        h.visible(false);
        set(h.process, "inProcessActivityState", launchingState);
        try {
            var states = (java.util.Map<?, ?>) call(h.atm, "appOpsUidStates", new Class<?>[0]);
            int capabilities = (int) call(states.get(UID), "capabilities", new Class<?>[0]);
            check((capabilities & android.app.ActivityManager.PROCESS_CAPABILITY_FOREGROUND_CAMERA) != 0,
                    "The admitted standalone foreground launch also contributes camera capability");
        } finally {
            set(h.process, "inProcessActivityState", null);
        }
        h.visible(true);
        check(h.ops.checkOperation(OP_CAMERA, UID, NAME) == MODE_ALLOWED, "A resumed activity contributes actual foreground capability");
        Token token = new Token();
        check(h.ops.startOperation(token, OP_CAMERA, UID, NAME, "one", false, false, null, false, 0, -1).getOpMode() == MODE_ALLOWED, "Visible foreground camera operation starts");
        h.visible(false);
        check(h.ops.checkOperation(OP_CAMERA, UID, NAME) == MODE_ALLOWED, "AOSP top-state settling preserves access briefly");
        Thread.sleep(5150);
        check(h.ops.checkOperation(OP_CAMERA, UID, NAME) == MODE_IGNORED, "Foreground capability expires after the AOSP settle interval");
        check(!h.ops.isOperationActive(OP_CAMERA, UID, NAME), "Running operation pauses when foreground mode is no longer allowed");
        h.visible(true);
        check(h.ops.checkOperation(OP_CAMERA, UID, NAME) == MODE_ALLOWED, "Returning to foreground commits immediately");
        check(h.ops.isOperationActive(OP_CAMERA, UID, NAME), "A balanced live start resumes with foreground access");
        flags(h, Manifest.permission.CAMERA, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT,
                PackageManager.FLAG_PERMISSION_REVOKED_COMPAT); drain(h);
        check(!h.ops.isOperationActive(OP_CAMERA, UID, NAME), "Permission flag revocation pauses a live operation without waiting for another check");
        flags(h, Manifest.permission.CAMERA, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT, 0); drain(h);
        check(h.ops.isOperationActive(OP_CAMERA, UID, NAME), "Restoring compatibility flags resumes the balanced live operation");
        h.ops.finishOperation(token, OP_CAMERA, UID, NAME, "one"); h.visible(false);
    }
    private static void restrictions(Harness h) throws Exception {
        Token operation = new Token(), restriction = new Token();
        start(h.ops, operation, "one", false);
        h.ops.setUserRestriction(OP_VIBRATE, true, restriction, 0, null);
        check(h.ops.checkOperation(OP_VIBRATE, UID, NAME) == MODE_IGNORED, "A live user restriction overrides allowed modes");
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME), "A user restriction pauses an existing start");
        restriction.die();
        check(h.ops.checkOperation(OP_VIBRATE, UID, NAME) == MODE_ALLOWED, "Restriction token death releases its restriction");
        check(h.ops.isOperationActive(OP_VIBRATE, UID, NAME), "Removing a restriction resumes the balanced start");
        h.ops.finishOperation(operation, OP_VIBRATE, UID, NAME, "one");
        h.ops.setAudioRestriction(OP_PLAY_AUDIO, new int[]{android.media.AudioAttributes.USAGE_NOTIFICATION}, MODE_IGNORED, null);
        check(h.ops.checkAudioOperation(OP_PLAY_AUDIO, android.media.AudioAttributes.USAGE_NOTIFICATION, UID, NAME) == MODE_IGNORED,
                "Audio usage restrictions participate in audio checks");
        h.ops.setAudioRestriction(OP_PLAY_AUDIO, new int[]{android.media.AudioAttributes.USAGE_NOTIFICATION}, MODE_ALLOWED, null);
    }
    private static void delivery(Harness h) throws Exception {
        h.pm.permissions().revokeRuntimePermission(NAME, Manifest.permission.CAMERA, "default:0", 0, "fixture");
        Token token = new Token(); AttributionSourceState own = h.source(h.owner, token);
        h.asApp(() -> check(h.checker.checkPermission(Manifest.permission.CAMERA, own, null, true, true, false, OP_NONE) == PERMISSION_HARD_DENIED,
                "PermissionChecker first enforces the runtime permission"));
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.CAMERA, "default:0", 0);
        h.ops.setUidMode(OP_CAMERA, UID, MODE_IGNORED);
        h.asApp(() -> check(h.checker.checkPermission(Manifest.permission.CAMERA, own, null, true, true, false, OP_NONE) == PERMISSION_SOFT_DENIED,
                "A granted permission with ignored AppOps returns soft denial"));
        h.ops.setUidMode(OP_CAMERA, UID, MODE_ALLOWED);
        h.visible(true);
        h.asApp(() -> check(h.checker.checkPermission(Manifest.permission.CAMERA, own, null, true, true, false, OP_NONE) == PERMISSION_GRANTED,
                "PermissionChecker starts an authorized delivery"));
        check(h.ops.isOperationActive(OP_CAMERA, UID, NAME), "PermissionChecker data delivery reaches AppOps start accounting");
        h.asApp(() -> h.checker.finishDataDelivery(OP_CAMERA, own, false));
        check(!h.ops.isOperationActive(OP_CAMERA, UID, NAME), "finishDataDelivery balances the exact recorded start");
        h.asApp(() -> h.checker.checkPermission(Manifest.permission.CAMERA, own, null, true, true, false, OP_NONE));
        token.die(); check(!h.ops.isOperationActive(OP_CAMERA, UID, NAME), "Attribution token death ends delivery");
        check(h.checker.checkOp(OP_VIBRATE, own, null, false, false) == PERMISSION_GRANTED, "checkOp supports operations without an associated permission");
        Token receiverToken = new Token(); AttributionSourceState receiver = h.source(h.peer, receiverToken);
        receiver.token = h.pm.permissions().registerAttributionSource(receiver);
        AttributionSourceState chain = h.source(h.owner, new Token()); chain.next = new AttributionSourceState[]{receiver};
        chain.token = h.pm.permissions().registerAttributionSource(chain);
        check(h.pm.permissions().isRegisteredAttributionSource(chain), "Registered attribution includes its exact chain");
        h.ops.setMode(OP_VIBRATE, UID + 1, PEER, MODE_IGNORED);
        h.asApp(() -> check(h.ops.startProxyOperationWithState(chain.token, OP_VIBRATE, chain, false, false, null, false, false, 0, 0, -1).getOpMode() == MODE_IGNORED,
                "Proxy start checks the receiving package mode"));
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME), "A failed receiver leaves no proxy operation behind");
        h.ops.setMode(OP_VIBRATE, UID + 1, PEER, MODE_ALLOWED);
        h.asApp(() -> check(h.checker.checkOp(OP_VIBRATE, chain, null, true, true) == PERMISSION_GRANTED, "Trusted chain delivery starts both real participants"));
        check(h.ops.isOperationActive(OP_VIBRATE, UID, NAME) && h.ops.isOperationActive(OP_VIBRATE, UID + 1, PEER), "Both proxy and receiver are accounted for");
        h.asApp(() -> check(h.ops.isProxying(OP_VIBRATE, NAME, "one", UID + 1, PEER),
                "The real proxy caller sees its running attributed operation"));
        check(!h.ops.isProxying(OP_VIBRATE, NAME, "one", UID + 1, PEER),
                "A different caller does not own the live proxy attribution");
        receiverToken.die();
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME) && !h.ops.isOperationActive(OP_VIBRATE, UID + 1, PEER), "Receiver death cleans up the whole attributed delivery");
        h.asApp(() -> check(!h.ops.isProxying(OP_VIBRATE, NAME, "one", UID + 1, PEER),
                "Finished proxy history is not reported as a running proxy"));

        Token replacementRoot = new Token(), replacementReceiver = new Token();
        AttributionSourceState next = h.source(h.peer, replacementReceiver);
        next.token = h.pm.permissions().registerAttributionSource(next);
        AttributionSourceState active = h.source(h.owner, replacementRoot); active.next = new AttributionSourceState[]{next};
        active.token = h.pm.permissions().registerAttributionSource(active);
        h.asApp(() -> check(h.checker.checkOp(OP_VIBRATE, active, null, true, true) == PERMISSION_GRANTED,
                "A fresh delivery owns the installed participant generations"));
        ApkPackage replacement = pkg(PEER, UID + 1, (byte)8);
        java.util.concurrent.CountDownLatch notified = new java.util.concurrent.CountDownLatch(1);
        AutoCloseable observer = h.pm.onPackageChange(value -> { if (value == replacement) notified.countDown(); });
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, replacement);
        call(h.pm, "packageInstalled", new Class<?>[]{ApkPackage.class, boolean.class, Object.class}, replacement, true, new Object());
        check(notified.await(5, TimeUnit.SECONDS), "The production package publication notifies lifecycle owners");
        observer.close();
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME) && !h.ops.isOperationActive(OP_VIBRATE, UID + 1, PEER),
                "Replacing a receiver retires the whole old data delivery");
        check(replacementRoot.recipients.isEmpty() && replacementReceiver.recipients.isEmpty(),
                "Replacement releases delivery tokens even while the old token objects remain alive");
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, h.peer);
    }
    /** Public PermissionChecker results and observer metadata, using owned fixture packages. */
    private static void permissionCheckerEdges() throws Exception {
        Harness h = new Harness();
        String name = "fixture.appops.unmapped";
        String permission = name + ".permission.OPERATION";
        ApkPackage declared = pkg(name, UID + 19, (byte)19);
        PackageImpl parsed = (PackageImpl)PackageImpl.forTesting(name, declared.apkPath);
        parsed.setEnabled(true); parsed.setTargetSdkVersion(36);
        var definition = new com.android.internal.pm.pkg.component.ParsedPermissionImpl();
        definition.setName(permission); definition.setPackageName(name);
        definition.setProtectionLevel(PermissionInfo.PROTECTION_NORMAL | PermissionInfo.PROTECTION_FLAG_APPOP);
        parsed.addPermission(definition);
        parsed.addUsesPermission(new com.android.internal.pm.pkg.component.ParsedUsesPermissionImpl(permission, 0, java.util.Set.of()));
        parsed.hideAsFinal(); set(declared, "parsed", parsed);
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, declared);
        check(AppOpsManager.permissionToOpCode(permission) == OP_NONE,
                "The declared app-op permission has no framework operation mapping");
        check(h.pm.permissions().checkPermission(name, permission) == PackageManager.PERMISSION_GRANTED,
                "The fixture has its normal permission independently of the missing app-op mapping");
        AttributionSourceState own = h.source(declared, new Token());
        for (boolean delivery : new boolean[]{false, true}) {
            check(h.checker.checkPermission(permission, own, null, delivery, delivery, false, OP_NONE)
                            == PERMISSION_HARD_DENIED,
                    "An app-op permission without its operation is hard denied before accounting");
        }

        ApkPackage[] participants = {
                pkg("fixture.appops.attribution.origin", UID + 20, (byte)20),
                pkg("fixture.appops.attribution.middle", UID + 21, (byte)21),
                pkg("fixture.appops.attribution.third", UID + 22, (byte)22),
                pkg("fixture.appops.attribution.fourth", UID + 23, (byte)23)};
        for (ApkPackage participant : participants) {
            call(h.pm, "add", new Class<?>[]{ApkPackage.class}, participant);
            h.ops.setUidMode(OP_VIBRATE, participant.uid(), MODE_ALLOWED);
            h.ops.setMode(OP_VIBRATE, participant.uid(), participant.packageName, MODE_ALLOWED);
            h.pm.permissions().grantRuntimePermission(participant.packageName,
                    Manifest.permission.READ_CONTACTS, "default:0", 0);
            check(h.ops.checkOperationRaw(OP_READ_CONTACTS, participant.uid(), participant.packageName, null) == MODE_ALLOWED,
                    "Each attribution participant has its own granted operation before the observer test");
        }
        attachedProcess(h, participants[0], PID + 20, new IApplicationThread.Default() {
            final IBinder token = new Binder();
            @Override public IBinder asBinder() { return token; }
        });
        // Explicit AOSP observer expectations: chain origin, middle nodes, final receiver,
        // privileged origin and datasource exclusion are distinct cases.
        for (boolean trusted : new boolean[]{false, true}) for (boolean datasource : new boolean[]{false, true}) {
            int count = trusted && datasource ? 4 : 3;
            AttributionSourceState[] nodes = new AttributionSourceState[count];
            for (int i = count - 1; i >= 0; i--) {
                nodes[i] = h.source(participants[i], new Token());
                if (trusted && i == 0) {
                    nodes[i].uid = android.os.Process.SYSTEM_UID;
                    nodes[i].packageName = "android"; nodes[i].attributionTag = null;
                }
                if (i + 1 < count) nodes[i].next = new AttributionSourceState[]{nodes[i + 1]};
                nodes[i].token = h.pm.permissions().registerAttributionSource(nodes[i]);
            }
            java.util.Map<String, List<Integer>> observed = new java.util.concurrent.ConcurrentHashMap<>();
            java.util.Set<Integer> chainIds = java.util.concurrent.ConcurrentHashMap.newKeySet();
            Token observerToken = new Token();
            var observer = new com.android.internal.app.IAppOpsStartedCallback.Default() {
                @Override public IBinder asBinder() { return observerToken; }
                @Override public void opStarted(int op, int uid, String pkg, String tag, int device,
                        int flags, int mode, int type, int attributionFlags, int chainId) {
                    if (type == AppOpsManager.OnOpStartedListener.START_TYPE_STARTED) {
                        observed.computeIfAbsent(pkg, ignored -> new java.util.concurrent.CopyOnWriteArrayList<>())
                                .add(attributionFlags);
                        chainIds.add(chainId);
                    }
                }
            };
            int op = datasource ? OP_READ_CONTACTS : OP_VIBRATE;
            h.service.startWatchingStarted(new int[]{op}, observer);
            try {
                Checked start = () -> {
                    int result = datasource
                        ? h.checker.checkPermission(Manifest.permission.READ_CONTACTS, nodes[0], null,
                                true, true, true, OP_NONE)
                        : h.checker.checkOp(OP_VIBRATE, nodes[0], null, true, true);
                    check(result == PERMISSION_GRANTED,
                            "The owned attribution chain starts (trusted=" + trusted + ", datasource="
                                    + datasource + "): result=" + result);
                };
                if (trusted) start.run(); else asCaller(participants[0].uid(), PID + 20, start);
                drain(h); drain(h);
                int trust = trusted ? ATTRIBUTION_FLAG_TRUSTED : ATTRIBUTION_FLAGS_NONE;
                java.util.Map<String, List<Integer>> expected = new java.util.LinkedHashMap<>();
                if (!datasource) expected.put(nodes[0].packageName, List.of(trust | ATTRIBUTION_FLAG_ACCESSOR));
                else if (!trusted) expected.put(nodes[0].packageName, List.of(ATTRIBUTION_FLAGS_NONE));
                for (int i = 1; i < count; i++) {
                    int role = i == count - 1 ? ATTRIBUTION_FLAG_RECEIVER
                            : datasource && i == 1 ? ATTRIBUTION_FLAG_ACCESSOR : ATTRIBUTION_FLAG_INTERMEDIARY;
                    expected.put(nodes[i].packageName, List.of(trust | role));
                }
                check(expected.equals(observed), "Attribution roles match AOSP: expected " + expected + ", got " + observed);
                check(chainIds.size() == 1 && !chainIds.contains(ATTRIBUTION_CHAIN_ID_NONE),
                        "All observer records identify the same actual attribution chain");
            } finally {
                Checked finish = () -> h.checker.finishDataDelivery(op, nodes[0], datasource);
                if (trusted) finish.run(); else asCaller(participants[0].uid(), PID + 20, finish);
                h.service.stopWatchingStarted(observer);
            }
            for (AttributionSourceState node : nodes) {
                check(!h.service.isOperationActive(op, node.uid, node.packageName),
                        "Finishing the attributed delivery balances every participant");
            }
            check(observerToken.recipients.isEmpty(), "Attribution observer teardown releases its death registration");
        }
    }

    private static void asCaller(int uid, int pid, Checked action) throws Exception {
        long identity = Binder.clearCallingIdentity();
        try { Binder.restoreCallingIdentity(((long)uid << 32) | pid); action.run(); }
        finally { Binder.restoreCallingIdentity(identity); }
    }

    @SuppressWarnings({"unchecked", "rawtypes"})
    private static void foregroundServiceExit() throws Exception {
        Harness h = new Harness();
        Object services = get(h.am, "mServices");
        set(services, "mNotifications", new com.gesher.server.NotificationManagerService());
        String name = NAME + ".AccountingService";
        var declared = new com.android.internal.pm.pkg.component.ParsedServiceImpl();
        declared.setPackageName(NAME); declared.setName(name); declared.setEnabled(true);
        declared.setExported(true); declared.setProcessName(NAME);
        PackageImpl parsed = (PackageImpl)PackageImpl.forTesting(NAME, h.owner.apkPath);
        parsed.setEnabled(true); parsed.setTargetSdkVersion(36); parsed.setUid(UID);
        parsed.addUsesPermission(new com.android.internal.pm.pkg.component.ParsedUsesPermissionImpl(
                Manifest.permission.VIBRATE, 0, java.util.Set.of()));
        parsed.addService(declared); parsed.hideAsFinal(); set(h.owner, "parsed", parsed);
        android.content.pm.ServiceInfo info = h.owner.serviceInfo(name, 0);
        check(info != null, "The owned service fixture uses declared manifest metadata");
        Class<?> recordType = type("ActiveServices$ServiceRecord");
        Object service = make(recordType,
                new Class<?>[]{android.content.pm.ServiceInfo.class, ApkPackage.class}, info, h.owner);
        var component = new android.content.ComponentName(NAME, name);
        ((java.util.Map<Object, Object>)get(services, "mServices")).put(component, service);
        set(service, "app", h.process); set(service, "created", true); set(service, "startRequested", true);
        set(service, "foregroundId", 41); set(service, "whileInUseAtStart", true);
        call(services, "setServiceForeground", new Class<?>[]{android.content.ComponentName.class,
                IBinder.class, int.class, android.app.Notification.class, int.class, int.class},
                component, service, 0, null, 0, 0);
        check(!(Boolean)get(service, "whileInUseAtStart"),
                "Explicit foreground exit discards the preceding start's visibility eligibility");
        check((Integer)get(service, "foregroundType") == 0 && (Integer)get(service, "foregroundCapabilities") == 0,
                "Foreground exit clears selected types and their capabilities");

        h.visible(true);
        Object activity = ((List<?>)get(h.process, "activities")).get(0);
        set(activity, "state", Enum.valueOf((Class)type("ActivityTaskManagerService$State"), "STOPPED"));
        set(service, "foregroundId", 42);
        h.ops.setUidMode(OP_VIBRATE, UID, MODE_FOREGROUND);
        java.util.concurrent.CountDownLatch inactive = new java.util.concurrent.CountDownLatch(1);
        AtomicInteger inactiveCount = new AtomicInteger();
        Token watcherToken = new Token(), operation = new Token();
        var watcher = new com.android.internal.app.IAppOpsActiveCallback.Default() {
            @Override public IBinder asBinder() { return watcherToken; }
            @Override public void opActiveChanged(int op, int uid, String pkg, String tag, int device,
                    boolean active, int flags, int chain) {
                if (!active) { inactiveCount.incrementAndGet(); inactive.countDown(); }
            }
        };
        h.service.startWatchingActive(new int[]{OP_VIBRATE}, watcher);
        try {
            check(h.ops.startOperation(operation, OP_VIBRATE, UID, NAME, null,
                            false, false, null, false, 0, -1).getOpMode() == MODE_ALLOWED,
                    "The service contributes foreground state to ordinary operation accounting");
            drain(h); drain(h);
            check((Boolean)call(services, "stopServiceToken",
                            new Class<?>[]{android.content.ComponentName.class, IBinder.class, int.class},
                            component, service, -1), "The owned service stops through the public server path");
            check(inactive.await(8, TimeUnit.SECONDS),
                    "Service removal publishes the settled inactive transition without a later AppOps query");
            drain(h);
            int active = 0;
            for (Object history : ((java.util.Map<?, ?>)get(h.service, "mHistory")).values()) {
                active += (Integer)get(history, "active");
            }
            check(active == 0 && inactiveCount.get() == 1,
                    "The published ledger and observer each reflect the service removal once");
            check(((java.util.Map<?, ?>)get(services, "mServices")).isEmpty()
                            && ((List<?>)get(h.atm, "mProcesses")).contains(h.process),
                    "A stopped Activity retains the process after its foreground service is gone");
        } finally {
            h.ops.finishOperation(operation, OP_VIBRATE, UID, NAME, null);
            h.service.stopWatchingActive(watcher);
        }
        check(watcherToken.recipients.isEmpty() && operation.recipients.isEmpty(),
                "Teardown releases operation and observer death registrations");
    }

    private static void persistence(Harness h) throws Exception {
        File directory = new File(System.getenv("ANDROID_DATA"), "appops-contract");
        if (!directory.isDirectory() && !directory.mkdirs()) throw new AssertionError("Cannot create isolated state directory");
        File file = File.createTempFile("appops-", ".xml", directory); if (!file.delete()) throw new AssertionError("Cannot prepare state path");
        AppOpsService first = persistent(h, file);
        first.setUidMode(OP_SCHEDULE_EXACT_ALARM, UID, MODE_ALLOWED);
        first.setMode(OP_VIBRATE, UID, NAME, MODE_DEFAULT);
        first.reloadNonHistoricalState();
        check(first.checkRawMode(OP_VIBRATE, UID, NAME) == MODE_DEFAULT,
                "Flushing the published mode preserves explicit default");
        AppOpsService second = persistent(h, file);
        check(second.checkRawMode(OP_SCHEDULE_EXACT_ALARM, UID, NAME) == MODE_ALLOWED, "UID grant survives restart for the same installed signer");
        check(second.checkRawMode(OP_VIBRATE, UID, NAME) == MODE_DEFAULT, "Explicit default mode survives restart");
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, pkg(NAME, UID, (byte)9));
        check(second.checkRawMode(OP_SCHEDULE_EXACT_ALARM, UID, NAME) == MODE_DEFAULT, "Signing replacement cannot inherit a UID mode");
        check(second.checkRawMode(OP_VIBRATE, UID, NAME) == MODE_ALLOWED, "Signing replacement cannot inherit package modes");
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, h.owner);
        call(h.pm, "revokePackageCapabilities", new Class<?>[]{String.class}, NAME);
        check(new File(file.getPath()).exists(), "Uninstall cleanup persists the retired ownership");
        check(persistent(h, file).checkRawMode(OP_SCHEDULE_EXACT_ALARM, UID, NAME) == MODE_DEFAULT, "Reinstall cannot recover retired UID grants");
        if (!file.delete()) throw new AssertionError("Cannot remove test state");
        persistenceScheduling(h, directory);
        sharedRetirement(false, false, false);
        sharedRetirement(true, false, false);
        sharedRetirement(false, true, false);
        sharedRetirement(false, false, true);
        sharedRetirement(false, true, true);
        retirementGeneration();
        legacyEligibility();
        legacyTransition(false, true, false, false, false);
        legacyTransition(false, true, true, false, false);
        legacyTransition(true, true, false, false, false);
        legacyTransition(false, false, false, false, false);
        legacyTransition(false, false, false, true, false);
        legacyTransition(false, true, false, false, true);
        legacyTransition(false, true, true, false, true);
        runtimeOnlyPublication();
        publicationRegrant();
        transitionRestartAfterWriteFailure();
    }
    /** Only the file I/O boundary is delayed or failed; production publication and XML remain real. */
    private static final class ControlledFile extends android.util.AtomicFile {
        final AtomicInteger writes = new AtomicInteger();
        final java.util.concurrent.CountDownLatch entered = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.CountDownLatch release = new java.util.concurrent.CountDownLatch(1);
        volatile boolean failFinish;
        ControlledFile(File path) { super(path); }
        @Override public java.io.FileOutputStream startWrite() throws java.io.IOException {
            if (writes.incrementAndGet() == 1) {
                entered.countDown();
                try {
                    if (!release.await(15, TimeUnit.SECONDS)) throw new java.io.IOException("Timed out in isolated slow-disk fixture");
                } catch (InterruptedException interrupted) {
                    Thread.currentThread().interrupt(); throw new java.io.IOException(interrupted);
                }
            }
            return super.startWrite();
        }
        @Override public void finishWrite(java.io.FileOutputStream output) {
            if (failFinish) throw new IllegalStateException("Isolated atomic-commit failure");
            super.finishWrite(output);
        }
    }
    private static void persistenceScheduling(Harness h, File directory) throws Exception {
        File path = File.createTempFile("coalesced-", ".xml", directory); path.delete();
        AppOpsService service = persistent(h, path);
        ControlledFile disk = new ControlledFile(path); set(get(service, "mStore"), "mFile", disk);
        Watcher watcher = new Watcher(); service.startWatchingMode(OP_VIBRATE, NAME, watcher);
        service.setMode(OP_VIBRATE, UID, NAME, MODE_IGNORED);
        check(service.checkRawMode(OP_VIBRATE, UID, NAME) == MODE_IGNORED, "The ordinary setter publishes before deferred serialization");
        check(disk.entered.await(5, TimeUnit.SECONDS), "The deferred writer eventually runs without a forced reload");
        try {
            java.util.concurrent.FutureTask<Void> mutation = new java.util.concurrent.FutureTask<>(() -> {
                synchronized (h.pm) { synchronized (get(service, "mLock")) { } }
                for (int i = 0; i < 20; i++) service.setMode(OP_VIBRATE, UID, NAME,
                        i % 2 == 0 ? MODE_DEFAULT : MODE_IGNORED);
                service.setMode(OP_VIBRATE, UID, NAME, MODE_ERRORED);
                return null;
            });
            Thread publisher = new Thread(mutation, "appops-persistence-contract"); publisher.setDaemon(true); publisher.start();
            mutation.get(3, TimeUnit.SECONDS);
            check(service.checkRawMode(OP_VIBRATE, UID, NAME) == MODE_ERRORED,
                    "Blocked serialization holds neither policy publication nor package/operation monitors");
            awaitCount(watcher.calls, 22);
            check(disk.writes.get() == 1, "Mutations during a blocked disk write coalesce without concurrent serialization");
        } finally { disk.release.countDown(); }
        service.reloadNonHistoricalState();
        check(disk.writes.get() == 2, "Explicit flush writes only the latest coalesced snapshot after the in-flight write");
        check(persistent(h, path).checkRawMode(OP_VIBRATE, UID, NAME) == MODE_ERRORED,
                "An older in-flight write cannot replace the newest durable policy");
        service.stopWatchingMode(watcher);
        check(watcher.token.recipients.isEmpty(), "Persistence callbacks release their watcher registration");

        disk.failFinish = true;
        service.setMode(OP_VIBRATE, UID, NAME, MODE_IGNORED);
        service.reloadNonHistoricalState();
        check(service.checkRawMode(OP_VIBRATE, UID, NAME) == MODE_IGNORED,
                "A failed flush/reload retains the newer in-memory decision");
        check(persistent(h, path).checkRawMode(OP_VIBRATE, UID, NAME) == MODE_ERRORED,
                "An interrupted atomic commit leaves the prior complete disk snapshot readable");
        disk.failFinish = false; service.reloadNonHistoricalState();
        check(persistent(h, path).checkRawMode(OP_VIBRATE, UID, NAME) == MODE_IGNORED,
                "A later explicit flush retries the latest dirty policy successfully");
        path.delete();

        File parent = File.createTempFile("unavailable-parent-", ".file", directory);
        File unavailable = new File(parent, "appops.xml");
        AppOpsService noStorage = persistent(h, unavailable);
        Watcher failedWriter = new Watcher(); noStorage.startWatchingMode(OP_VIBRATE, NAME, failedWriter);
        noStorage.setMode(OP_VIBRATE, UID, NAME, MODE_IGNORED);
        awaitCount(failedWriter.calls, 1);
        noStorage.reloadNonHistoricalState();
        check(noStorage.checkRawMode(OP_VIBRATE, UID, NAME) == MODE_IGNORED,
                "An unavailable state parent cannot abort synchronous policy or observer publication");
        noStorage.setMode(OP_VIBRATE, UID, NAME, MODE_DEFAULT);
        check(parent.delete() && parent.mkdir(), "The isolated unavailable state path can recover");
        noStorage.reloadNonHistoricalState();
        check(persistent(h, unavailable).checkRawMode(OP_VIBRATE, UID, NAME) == MODE_DEFAULT,
                "Storage recovery persists the current decision without reverting it");
        noStorage.stopWatchingMode(failedWriter); unavailable.delete(); parent.delete();

        Object policy = h.pm.permissions(), permissionWriter = get(policy, "mWriter");
        check((Boolean)call(permissionWriter, "flush", new Class<?>[0]), "Permission state reaches its explicit durability boundary");
        android.util.AtomicFile permissionFile = (android.util.AtomicFile)get(policy, "mPermissionFile");
        File blocked = File.createTempFile("permission-parent-", ".file", directory);
        try {
            set(policy, "mPermissionFile", new android.util.AtomicFile(new File(blocked, "permissions")));
            h.ops.setUidMode(OP_CAMERA, UID, MODE_IGNORED);
            check(h.pm.permissions().checkPermission(NAME, Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED
                    && h.ops.checkOperationRaw(OP_CAMERA, UID, NAME, null) == MODE_IGNORED,
                    "Runtime UID setters publish compatibility flags even while their permission file is unavailable");
            check(!(Boolean)call(permissionWriter, "flush", new Class<?>[0]), "Permission serialization failure is contained by the writer");
        } finally { set(policy, "mPermissionFile", permissionFile); blocked.delete(); }
        check((Boolean)call(permissionWriter, "flush", new Class<?>[0]), "A recovered permission writer retries its latest flag snapshot");
        Object restored = restoredPermissions(h);
        check((Integer)call(restored, "runtimeOpMode", new Class<?>[]{int.class, int.class}, OP_CAMERA, UID) == MODE_IGNORED,
                "Compatibility permission flags survive restart as the source of runtime AppOps policy");
        h.ops.setUidMode(OP_CAMERA, UID, MODE_ALLOWED);
        flags(h, Manifest.permission.CAMERA, PackageManager.FLAG_PERMISSION_ONE_TIME | PackageManager.FLAG_PERMISSION_USER_SET,
                PackageManager.FLAG_PERMISSION_ONE_TIME | PackageManager.FLAG_PERMISSION_USER_SET);
        check((Boolean)call(permissionWriter, "flush", new Class<?>[0]), "A session flag snapshot can be serialized without conferring a durable grant");
        restored = restoredPermissions(h);
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED
                && (Integer)call(restored, "runtimeOpMode", new Class<?>[]{int.class, int.class}, OP_CAMERA, UID) == MODE_IGNORED,
                "A one-time grant remains live in memory but cannot survive policy restart");
        flags(h, Manifest.permission.CAMERA, PackageManager.FLAG_PERMISSION_ONE_TIME | PackageManager.FLAG_PERMISSION_USER_SET, 0);
        check((Boolean)call(permissionWriter, "flush", new Class<?>[0]), "The final restored runtime permission state is durable");
    }
    private static Object restoredPermissions(Harness h) throws Exception {
        Object restored = make(type("PermissionPolicy"), new Class<?>[]{PackageManagerService.class}, h.pm);
        if (!binder) {
            Object catalog = get(restored, "mCatalog");
            set(catalog, "mFramework", new java.util.LinkedHashMap<>((java.util.Map<?, ?>)get(get(h.pm.permissions(), "mCatalog"), "mFramework")));
            set(catalog, "mLoaded", true);
        }
        return restored;
    }

    private static void drainPackages(Harness h) throws Exception {
        ((java.util.concurrent.ExecutorService)get(h.pm, "mPackageEventExecutor")).submit(() -> { }).get(5, TimeUnit.SECONDS);
        drain(h); drain(h);
    }

    private static void publish(Harness h, ApkPackage pkg, boolean replacing) throws Exception {
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, pkg);
        call(h.pm, "packageInstalled", new Class<?>[]{ApkPackage.class, boolean.class, Object.class}, pkg, replacing, new Object());
        drainPackages(h);
    }

    private static void retire(Harness h, ApkPackage pkg) throws Exception {
        call(h.pm, "beginPackageRemoval", new Class<?>[]{ApkPackage.class}, pkg);
        call(h.pm, "revokePackageCapabilities", new Class<?>[]{String.class}, pkg.packageName);
        h.pm.permissions().forgetPackage(pkg.packageName);
        call(h.pm, "remove", new Class<?>[]{String.class}, pkg.packageName);
        call(h.pm, "endPackageRemoval", new Class<?>[]{ApkPackage.class}, pkg);
        drainPackages(h);
    }

    private static Object rebootPermissions(Harness h) throws Exception {
        Object policy = restoredPermissions(h);
        call(policy, "initializePackages", new Class<?>[0]);
        check((Boolean)call(get(policy, "mWriter"), "flush", new Class<?>[0]), "Boot permission reconciliation reaches durable state");
        return policy;
    }

    private static int permissionFlags(Object policy, String name, String permission) throws Exception {
        return (Integer)call(policy, "getPermissionFlags", new Class<?>[]{String.class, String.class, String.class, int.class},
                name, permission, "default:0", 0);
    }

    private static Object activateServices(Harness h) throws Exception {
        Object previous = field(type("Services"), "sLast").get(null);
        field(type("Services"), "sLast").set(null, serviceContexts.runtime(h.pm, h.atm, h.am));
        return previous;
    }

    /** AOSP's ordinary runtime-flag transitions, through actual package publication. */
    private static void legacyTransition(boolean priorGrant, boolean userDecision, boolean clearCompat,
            boolean clearReview, boolean removeLegacy) throws Exception {
        Harness h = new Harness(); requested(h.owner, 36, Manifest.permission.READ_CONTACTS);
        flags(h, Manifest.permission.READ_CONTACTS, PackageManager.MASK_PERMISSION_FLAGS_ALL, 0);
        h.pm.permissions().revokeRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0, "transition setup");
        if (priorGrant) h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0);
        if (userDecision) flags(h, Manifest.permission.READ_CONTACTS,
                PackageManager.FLAG_PERMISSION_USER_SET | PackageManager.FLAG_PERMISSION_USER_FIXED,
                PackageManager.FLAG_PERMISSION_USER_SET | PackageManager.FLAG_PERMISSION_USER_FIXED);
        drainPackages(h);
        ApkPackage legacy = pkg("fixture.appops.transition.legacy", UID, (byte)7, 22);
        requested(legacy, 22, Manifest.permission.READ_CONTACTS);
        Watcher watcher = new Watcher(); h.service.startWatchingMode(OP_READ_CONTACTS, NAME, watcher);
        Token operation = new Token(); AtomicInteger exits = new AtomicInteger();
        set(h.process, "thread", new IApplicationThread.Default() {
            final Binder token = new Binder();
            @Override public IBinder asBinder() { return token; }
            @Override public void scheduleExit() { exits.incrementAndGet(); operation.die(); }
        });
        Object previousServices = activateServices(h);
        try {
            publish(h, legacy, false);
            boolean deniedLegacyOp = !priorGrant && userDecision;
            check(h.pm.permissions().checkPermission(NAME, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_GRANTED,
                    "Actual legacy requester admission installs the UID legacy grant");
            int admittedFlags = permissionFlags(h.pm.permissions(), NAME, Manifest.permission.READ_CONTACTS);
            check(h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, NAME, null) == (deniedLegacyOp ? MODE_IGNORED : MODE_ALLOWED)
                    && ((admittedFlags & PackageManager.FLAG_PERMISSION_REVOKED_COMPAT) != 0) == deniedLegacyOp,
                    "Publication preserves a previous user denial as AppOps compatibility revocation");
            check(((admittedFlags & PackageManager.FLAG_PERMISSION_REVIEW_REQUIRED) != 0) == (!priorGrant && !userDecision),
                    "Only a previously empty permission state receives automatic legacy review");
            if (clearCompat) h.ops.setUidMode(OP_READ_CONTACTS, UID, MODE_ALLOWED);
            if (clearReview) flags(h, Manifest.permission.READ_CONTACTS, PackageManager.FLAG_PERMISSION_REVIEW_REQUIRED, 0);
            drainPackages(h);
            int expectedLegacyMode = deniedLegacyOp && !clearCompat ? MODE_IGNORED : MODE_ALLOWED;
            check(h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, NAME, null) == expectedLegacyMode,
                    "An authorized compatibility or review decision takes effect on the existing legacy grant");
            int flagsAfterDecision = permissionFlags(h.pm.permissions(), NAME, Manifest.permission.READ_CONTACTS);
            for (int i = 0; i < 3; i++) {
                h.pm.permissions().checkPermission(NAME, Manifest.permission.READ_CONTACTS);
                h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, NAME, null);
            }
            check(permissionFlags(h.pm.permissions(), NAME, Manifest.permission.READ_CONTACTS) == flagsAfterDecision,
                    "Permission and mode reads never reintroduce cleared compatibility revocation");
            ApkPackage republished = pkg(legacy.packageName, UID, (byte)7, 22);
            requested(republished, 22, Manifest.permission.READ_CONTACTS);
            publish(h, republished, true); legacy = republished;
            check(h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, NAME, null) == expectedLegacyMode
                    && permissionFlags(h.pm.permissions(), NAME, Manifest.permission.READ_CONTACTS) == flagsAfterDecision,
                    "A later legacy publication retains the prior compatibility and review decision");
            check((Boolean)call(get(h.pm.permissions(), "mWriter"), "flush", new Class<?>[0]), "The reconciled legacy basis and flags persist together");
            Object reboot = rebootPermissions(h);
            check((Integer)call(reboot, "runtimeOpMode", new Class<?>[]{int.class, int.class}, OP_READ_CONTACTS, UID) == expectedLegacyMode
                    && permissionFlags(reboot, NAME, Manifest.permission.READ_CONTACTS) == flagsAfterDecision,
                    "Boot reconciliation preserves stored legacy grant basis, including a legitimate compat clear");
            if (expectedLegacyMode == MODE_ALLOWED) h.ops.startOperation(operation, OP_READ_CONTACTS, UID, NAME, null,
                    false, false, null, false, 0, -1);
            if (removeLegacy) {
                retire(h, legacy);
                check(h.pm.permissions().checkPermission(NAME, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_GRANTED
                        && h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, NAME, null) == expectedLegacyMode,
                        "Removing one requester retains the UID flag state still requested by a surviving member");
                ApkPackage modern = pkg(NAME, UID, (byte)7);
                requested(modern, 36, Manifest.permission.READ_CONTACTS);
                publish(h, modern, true);
            } else {
                ApkPackage modern = pkg(legacy.packageName, UID, (byte)7);
                requested(modern, 36, Manifest.permission.READ_CONTACTS);
                publish(h, modern, true);
            }
            boolean finalGrant = priorGrant || clearCompat || clearReview;
            check(h.pm.permissions().checkPermission(NAME, Manifest.permission.READ_CONTACTS)
                    == (finalGrant ? PackageManager.PERMISSION_GRANTED : PackageManager.PERMISSION_DENIED)
                    && h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, NAME, null) == (finalGrant ? MODE_ALLOWED : MODE_IGNORED),
                    "Modern publication promotes reviewed grants and revokes unreviewed or compatibility-denied grants");
            int upgradedFlags = permissionFlags(h.pm.permissions(), NAME, Manifest.permission.READ_CONTACTS);
            check((upgradedFlags & (PackageManager.FLAG_PERMISSION_REVIEW_REQUIRED
                    | PackageManager.FLAG_PERMISSION_REVOKE_WHEN_REQUESTED | PackageManager.FLAG_PERMISSION_REVOKED_COMPAT)) == 0,
                    "Modern reconciliation removes obsolete legacy review and compatibility state");
            check(exits.get() == (finalGrant ? 0 : 1) && (Boolean)get(h.process, "dead") == !finalGrant,
                    "Disappearing legacy binary authority follows normal UID process retirement even when raw mode stays ignored");
            check(h.ops.isOperationActive(OP_READ_CONTACTS, UID, NAME) == (finalGrant && !removeLegacy),
                    "Grant loss or package replacement cannot retain the old operation generation");
            check((Boolean)call(get(h.pm.permissions(), "mWriter"), "flush", new Class<?>[0]), "Modern transition flags are durable");
            reboot = rebootPermissions(h);
            check((Integer)call(reboot, "runtimeOpMode", new Class<?>[]{int.class, int.class}, OP_READ_CONTACTS, UID)
                    == (finalGrant ? MODE_ALLOWED : MODE_IGNORED), "The modern transition survives policy restart");
        } finally {
            field(type("Services"), "sLast").set(null, previousServices);
            h.service.stopWatchingMode(watcher); operation.die();
        }
        check(watcher.token.recipients.isEmpty() && operation.recipients.isEmpty(), "Transition observers and client ownership are released");
    }

    private static void runtimeOnlyPublication() throws Exception {
        Harness h = new Harness(); requested(h.owner, 36, Manifest.permission.ANSWER_PHONE_CALLS);
        h.pm.permissions().updatePermissionFlags(NAME, Manifest.permission.ANSWER_PHONE_CALLS, PackageManager.MASK_PERMISSION_FLAGS_ALL, 0,
                true, "default:0", 0);
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0);
        h.pm.permissions().updatePermissionFlags(NAME, Manifest.permission.ANSWER_PHONE_CALLS,
                PackageManager.FLAG_PERMISSION_USER_SET | PackageManager.FLAG_PERMISSION_USER_FIXED | PackageManager.FLAG_PERMISSION_RESTRICTION_SYSTEM_EXEMPT,
                PackageManager.FLAG_PERMISSION_USER_SET | PackageManager.FLAG_PERMISSION_USER_FIXED | PackageManager.FLAG_PERMISSION_RESTRICTION_SYSTEM_EXEMPT,
                true, "default:0", 0);
        drainPackages(h);
        ApkPackage legacy = pkg("fixture.appops.transition.runtimeonly", UID, (byte)7, 22);
        requested(legacy, 22, Manifest.permission.ANSWER_PHONE_CALLS);
        publish(h, legacy, false);
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.PERMISSION_DENIED
                && permissionFlags(h.pm.permissions(), NAME, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.FLAG_PERMISSION_RESTRICTION_SYSTEM_EXEMPT,
                "Runtime-only legacy admission removes previous runtime and user flags while retaining restriction exemptions");
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0);
        ApkPackage unrelated = pkg("fixture.appops.transition.unrelated", UID, (byte)7, 22);
        requested(unrelated, 22); publish(h, unrelated, false);
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.PERMISSION_GRANTED,
                "Publishing a nonrequester does not reevaluate an unrelated runtime-only grant");
        ApkPackage modern = pkg(legacy.packageName, UID, (byte)7);
        requested(modern, 36, Manifest.permission.ANSWER_PHONE_CALLS); publish(h, modern, true);
        check(h.ops.checkOperationRaw(OP_ANSWER_PHONE_CALLS, UID, NAME, null) == MODE_ALLOWED,
                "A valid explicit runtime-only grant is retained when its requesters become modern");
        retire(h, modern); retire(h, unrelated);
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.PERMISSION_GRANTED,
                "Removing shared siblings retains the explicit grant still requested by the modern owner");
    }

    private static void publicationRegrant() throws Exception {
        Harness h = new Harness(); requested(h.owner, 36, Manifest.permission.ANSWER_PHONE_CALLS);
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0);
        drainPackages(h);
        Watcher watcher = new Watcher(); h.service.startWatchingMode(OP_ANSWER_PHONE_CALLS, NAME, watcher);
        AtomicInteger exits = new AtomicInteger();
        set(h.process, "thread", new IApplicationThread.Default() {
            final Binder token = new Binder();
            @Override public IBinder asBinder() { return token; }
            @Override public void scheduleExit() { exits.incrementAndGet(); }
        });
        Object previousServices = activateServices(h), publicationLock = new Object();
        ApkPackage legacy = pkg("fixture.appops.transition.locked", UID, (byte)7, 22);
        requested(legacy, 22, Manifest.permission.ANSWER_PHONE_CALLS);
        try {
            synchronized (publicationLock) {
                call(h.pm, "add", new Class<?>[]{ApkPackage.class, Object.class}, legacy, publicationLock);
                check(h.pm.permissions().checkPermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.PERMISSION_DENIED,
                        "Publication exposes reconciled permission policy before returning from the package transaction");
                h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0);
                check(watcher.calls.get() == 0 && exits.get() == 0, "Publication locks gate callbacks and process retirement, not synchronous policy updates");
            }
            drainPackages(h); awaitCount(watcher.calls, 2);
            check(exits.get() == 0 && !(Boolean)get(h.process, "dead"),
                    "Queued revocation rechecks a newer legitimate grant before retiring a process generation");
        } finally {
            field(type("Services"), "sLast").set(null, previousServices); h.service.stopWatchingMode(watcher);
        }
        check(watcher.token.recipients.isEmpty(), "Publication ordering leaves no watcher death registration");
    }

    private static void transitionRestartAfterWriteFailure() throws Exception {
        Harness h = new Harness(); requested(h.owner, 36, Manifest.permission.READ_CONTACTS);
        flags(h, Manifest.permission.READ_CONTACTS, PackageManager.MASK_PERMISSION_FLAGS_ALL, 0);
        h.pm.permissions().revokeRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0, "restart transition");
        flags(h, Manifest.permission.READ_CONTACTS, PackageManager.FLAG_PERMISSION_USER_SET | PackageManager.FLAG_PERMISSION_USER_FIXED,
                PackageManager.FLAG_PERMISSION_USER_SET | PackageManager.FLAG_PERMISSION_USER_FIXED);
        Object policy = h.pm.permissions(), writer = get(policy, "mWriter");
        check((Boolean)call(writer, "flush", new Class<?>[0]), "The prior user denial is durably recorded before package admission");
        android.util.AtomicFile original = (android.util.AtomicFile)get(policy, "mPermissionFile");
        ControlledFile disk = new ControlledFile(original.getBaseFile()); disk.release.countDown(); disk.failFinish = true;
        set(policy, "mPermissionFile", disk);
        try {
            ApkPackage legacy = pkg("fixture.appops.transition.recovery", UID, (byte)7, 22);
            requested(legacy, 22, Manifest.permission.READ_CONTACTS); publish(h, legacy, false);
            check(!(Boolean)call(writer, "flush", new Class<?>[0]), "A failed deferred transition write keeps the earlier complete permission snapshot");
            Object reboot = rebootPermissions(h);
            check((Integer)call(reboot, "runtimeOpMode", new Class<?>[]{int.class, int.class}, OP_READ_CONTACTS, UID) == MODE_IGNORED
                    && (permissionFlags(reboot, NAME, Manifest.permission.READ_CONTACTS) & PackageManager.FLAG_PERMISSION_REVOKED_COMPAT) != 0,
                    "Boot reconciles the installed legacy requester with the prior durable user denial after a write failure");
        } finally { set(policy, "mPermissionFile", original); call(writer, "flush", new Class<?>[0]); }
    }

    private static void requested(ApkPackage pkg, int target, String... permissions) throws Exception {
        PackageImpl parsed = (PackageImpl)PackageImpl.forTesting(pkg.packageName, pkg.apkPath);
        parsed.setEnabled(true); parsed.setTargetSdkVersion(target);
        for (String permission : permissions) parsed.addUsesPermission(
                new com.android.internal.pm.pkg.component.ParsedUsesPermissionImpl(permission, 0, java.util.Set.of()));
        parsed.hideAsFinal(); set(pkg, "parsed", parsed);
    }

    @SuppressWarnings("unchecked")
    private static Object attachedProcess(Harness h, ApkPackage pkg, int pid, IApplicationThread thread) throws Exception {
        long identity = Binder.clearCallingIdentity();
        Object process;
        try {
            Binder.restoreCallingIdentity(((long)pkg.uid() << 32) | pid);
            process = make(type("ActivityTaskManagerService$ProcessRecord"),
                    new Class<?>[]{h.atm.getClass(), int.class, IApplicationThread.class}, h.atm, pid, thread);
        } finally { Binder.restoreCallingIdentity(identity); }
        set(process, "packageName", pkg.packageName); set(process, "processName", pkg.packageName + ":" + pid);
        set(process, "packageCode", pkg); set(process, "ready", true);
        ((List<Object>)get(h.atm, "mProcesses")).add(process);
        return process;
    }

    /** Probe availability without introducing a policy-to-operation lock order. */
    private static void inspectRetirementMonitors(Harness h, Object policy, Object operationLock) {
        synchronized (h.pm) { }
        synchronized (policy) { }
        synchronized (operationLock) { }
    }

    /** Real uninstall stages and killUid/processDied, with only APK, client death and disk boundaries controlled. */
    private static void sharedRetirement(boolean stillRequested, boolean legacy, boolean failDisk) throws Exception {
        Harness h = new Harness(legacy ? 22 : 36, Manifest.permission.READ_CONTACTS);
        ApkPackage sibling = pkg("fixture.appops.remaining", UID, (byte)7);
        requested(sibling, 36, stillRequested ? new String[]{Manifest.permission.READ_CONTACTS} : new String[0]);
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, sibling);
        flags(h, Manifest.permission.READ_CONTACTS, PackageManager.MASK_PERMISSION_FLAGS_ALL,
                PackageManager.FLAG_PERMISSION_USER_SET | PackageManager.FLAG_PERMISSION_USER_FIXED);
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0);
        drain(h); drain(h);
        Object policy = h.pm.permissions(), writer = get(policy, "mWriter");
        check((Boolean)call(writer, "flush", new Class<?>[0]), "The shared-UID grant is durable before retirement");
        android.util.AtomicFile originalFile = (android.util.AtomicFile)get(policy, "mPermissionFile");
        ControlledFile disk = new ControlledFile(originalFile.getBaseFile()); disk.failFinish = failDisk;
        Object previousServices = field(type("Services"), "sLast").get(null);
        Object currentServices = serviceContexts.runtime(h.pm, h.atm, h.am);
        Token operation = new Token(), delivery = new Token(), secondOperation = new Token(), unrelatedOperation = new Token();
        AtomicInteger exits = new AtomicInteger(), secondExits = new AtomicInteger(), unrelatedExits = new AtomicInteger();
        java.util.concurrent.atomic.AtomicBoolean unlocked = new java.util.concurrent.atomic.AtomicBoolean(true);
        Object operationLock = get(h.service, "mLock");
        IApplicationThread exiting = new IApplicationThread.Default() {
            final Binder token = new Binder();
            @Override public IBinder asBinder() { return token; }
            @Override public void scheduleExit() {
                if (Thread.holdsLock(h.pm) || Thread.holdsLock(policy) || Thread.holdsLock(h.atm)
                        || Thread.holdsLock(operationLock)) unlocked.set(false);
                exits.incrementAndGet(); operation.die(); delivery.die();
            }
        };
        set(h.process, "packageName", sibling.packageName); set(h.process, "processName", sibling.packageName);
        set(h.process, "packageCode", sibling); set(h.process, "thread", exiting);
        Object second = attachedProcess(h, sibling, PID + 1, new IApplicationThread.Default() {
            final Binder token = new Binder();
            @Override public IBinder asBinder() { return token; }
            @Override public void scheduleExit() { secondExits.incrementAndGet(); secondOperation.die(); }
        });
        Object unrelated = attachedProcess(h, h.peer, PID + 2, new IApplicationThread.Default() {
            final Binder token = new Binder();
            @Override public IBinder asBinder() { return token; }
            @Override public void scheduleExit() { unrelatedExits.incrementAndGet(); unrelatedOperation.die(); }
        });
        Watcher watcher = new Watcher(); h.service.startWatchingMode(OP_READ_CONTACTS, sibling.packageName, watcher);
        java.util.concurrent.FutureTask<Void> retirement = null;
        try {
            field(type("Services"), "sLast").set(null, currentServices);
            check(h.ops.startOperation(operation, OP_READ_CONTACTS, UID, sibling.packageName, null,
                    false, false, null, false, 0, -1).getOpMode() == MODE_ALLOWED,
                    "The sibling uses the UID grant before its requester leaves");
            h.ops.startOperation(secondOperation, OP_READ_CONTACTS, UID, sibling.packageName, null,
                    false, false, null, false, 0, -1);
            h.ops.startOperation(unrelatedOperation, OP_VIBRATE, UID + 1, PEER, null,
                    false, false, null, false, 0, -1);
            AttributionSourceState source = h.source(sibling, delivery); source.attributionTag = null;
            h.asApp(() -> check(h.checker.checkPermission(Manifest.permission.READ_CONTACTS, source, null,
                    true, true, false, OP_NONE) == PERMISSION_GRANTED, "The shared UID owns a real permission data delivery"));
            call(h.pm, "beginPackageRemoval", new Class<?>[]{ApkPackage.class}, h.owner);
            call(h.pm, "revokePackageCapabilities", new Class<?>[]{String.class}, NAME);
            check(h.ops.isOperationActive(OP_READ_CONTACTS, UID, sibling.packageName),
                    "Removing the departing package's capabilities does not preempt the sibling's permission transition");
            set(policy, "mPermissionFile", disk);
            retirement = new java.util.concurrent.FutureTask<>(() -> { h.pm.permissions().forgetPackage(NAME); return null; });
            Thread remover = new Thread(retirement, "shared-permission-retirement-contract"); remover.setDaemon(true); remover.start();
            check(disk.entered.await(5, TimeUnit.SECONDS), "Uninstall reaches its explicit permission durability boundary");
            java.util.concurrent.FutureTask<Void> inspect = new java.util.concurrent.FutureTask<>(() -> {
                inspectRetirementMonitors(h, policy, operationLock);
                return null;
            });
            Thread observer = new Thread(inspect, "shared-retirement-monitor-contract"); observer.setDaemon(true); observer.start();
            inspect.get(3, TimeUnit.SECONDS);
            check(!retirement.isDone(), "Disk durability waits without retaining package, permission or AppOps monitors");
            drain(h); drain(h); awaitCount(watcher.calls, stillRequested ? 0 : 1);
            check(h.pm.permissions().checkPermission(sibling.packageName, Manifest.permission.READ_CONTACTS)
                    == (stillRequested ? PackageManager.PERMISSION_GRANTED : PackageManager.PERMISSION_DENIED)
                    && h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, sibling.packageName, null)
                    == (stillRequested ? MODE_ALLOWED : MODE_IGNORED),
                    "Live permission and raw AppOps use the surviving membership before registry removal");
            check(h.ops.isOperationActive(OP_READ_CONTACTS, UID, sibling.packageName) == stillRequested,
                    "Retirement updates active shared-UID operations even while persistence is blocked");
            check(exits.get() == (stillRequested ? 0 : 1) && secondExits.get() == (stillRequested ? 0 : 1)
                    && (Boolean)get(h.process, "dead") == !stillRequested && (Boolean)get(second, "dead") == !stillRequested,
                    "Grant loss retires every attached shared-UID process through normal processDied exactly once");
            check(unlocked.get() && unrelatedExits.get() == 0 && !(Boolean)get(unrelated, "dead")
                    && h.ops.isOperationActive(OP_VIBRATE, UID + 1, PEER),
                    "UID revocation calls clients outside service monitors and preserves unrelated processes");
            check((operation.recipients.isEmpty() && delivery.recipients.isEmpty() && secondOperation.recipients.isEmpty())
                    == !stillRequested, "Normal process retirement and Binder death release starts and delivery ownership");
            int retainedFlags = h.pm.permissions().getPermissionFlags(sibling.packageName,
                    Manifest.permission.READ_CONTACTS, "default:0", 0);
            check(stillRequested ? (retainedFlags & PackageManager.FLAG_PERMISSION_USER_FIXED) != 0 : retainedFlags == 0,
                    "Permission trimming retains a surviving requester's flags and removes an unrequested UID grant");
            disk.release.countDown();
            if (failDisk) {
                java.util.concurrent.FutureTask<Void> pending = retirement;
                rejects(IllegalStateException.class, () -> {
                    try { pending.get(5, TimeUnit.SECONDS); }
                    catch (java.util.concurrent.ExecutionException failure) { throw (Exception)failure.getCause(); }
                });
                check(h.pm.get(NAME) == h.owner, "A failed durability boundary has not removed the installed package");
                if (legacy) call(h.pm, "recoveredPackageRemovals", new Class<?>[0]);
                else call(h.pm, "endPackageRemoval", new Class<?>[]{ApkPackage.class}, h.owner);
                drain(h); drain(h); awaitCount(watcher.calls, legacy ? 2 : 1);
                check(h.pm.permissions().checkPermission(sibling.packageName, Manifest.permission.READ_CONTACTS)
                        == (legacy ? PackageManager.PERMISSION_GRANTED : PackageManager.PERMISSION_DENIED),
                        "Rollback restores installed legacy manifest authority without resurrecting deleted runtime grants");
                check(!h.ops.isOperationActive(OP_READ_CONTACTS, UID, sibling.packageName),
                        "Rollback cannot resurrect a retired process's starts or data delivery");
            } else {
                retirement.get(5, TimeUnit.SECONDS);
                call(h.pm, "remove", new Class<?>[]{String.class}, NAME);
                call(h.pm, "endPackageRemoval", new Class<?>[]{ApkPackage.class}, h.owner);
                Object restored = restoredPermissions(h);
                check((Integer)call(restored, "runtimeOpMode", new Class<?>[]{int.class, int.class}, OP_READ_CONTACTS, UID)
                        == (stillRequested ? MODE_ALLOWED : MODE_IGNORED),
                        "A restarted policy agrees with the committed shared-UID retirement");
                ApkPackage replacement = pkg(NAME, UID, (byte)7);
                requested(replacement, 36, Manifest.permission.READ_CONTACTS);
                call(h.pm, "add", new Class<?>[]{ApkPackage.class}, replacement);
                check(h.pm.permissions().checkPermission(NAME, Manifest.permission.READ_CONTACTS)
                        == (stillRequested ? PackageManager.PERMISSION_GRANTED : PackageManager.PERMISSION_DENIED),
                        "Reinstall uses current shared-UID permission state and cannot inherit the removed grant");
            }
            check(((java.util.Map<?, ?>)get(policy, "mForgottenPackages")).isEmpty(),
                    "Committed and rolled-back removals release their generation retirement markers");
        } finally {
            disk.release.countDown();
            if (retirement != null) try { retirement.get(5, TimeUnit.SECONDS); } catch (java.util.concurrent.ExecutionException expected) { }
            set(policy, "mPermissionFile", originalFile);
            call(writer, "flush", new Class<?>[0]);
            field(type("Services"), "sLast").set(null, previousServices);
            h.service.stopWatchingMode(watcher);
            operation.die(); delivery.die(); secondOperation.die(); unrelatedOperation.die();
        }
        check(watcher.token.recipients.isEmpty() && ((java.util.Map<?, ?>)get(h.service, "mClients")).isEmpty(),
                "Shared retirement leaves no client starts or watcher death registrations after teardown");
    }

    private static void retirementGeneration() throws Exception {
        Harness h = new Harness(); requested(h.owner, 36, Manifest.permission.READ_CONTACTS);
        ApkPackage sibling = pkg("fixture.appops.remaining", UID, (byte)7);
        requested(sibling, 36); call(h.pm, "add", new Class<?>[]{ApkPackage.class}, sibling);
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0);
        drain(h); drain(h);
        ApkPackage replacement = pkg(sibling.packageName, UID, (byte)7);
        requested(replacement, 36, Manifest.permission.READ_CONTACTS);
        Token operation = new Token(); AtomicInteger exits = new AtomicInteger(), laterExits = new AtomicInteger();
        set(h.process, "packageName", sibling.packageName); set(h.process, "processName", sibling.packageName);
        set(h.process, "packageCode", sibling);
        set(h.process, "thread", new IApplicationThread.Default() {
            final Binder token = new Binder();
            @Override public IBinder asBinder() { return token; }
            @Override public void scheduleExit() {
                exits.incrementAndGet();
                try {
                    call(h.pm, "add", new Class<?>[]{ApkPackage.class}, replacement);
                    h.pm.permissions().grantRuntimePermission(replacement.packageName,
                            Manifest.permission.READ_CONTACTS, "default:0", 0);
                } catch (Exception failure) { throw new AssertionError(failure); }
            }
        });
        Object later = attachedProcess(h, sibling, PID + 1, new IApplicationThread.Default() {
            final Binder token = new Binder();
            @Override public IBinder asBinder() { return token; }
            @Override public void scheduleExit() { laterExits.incrementAndGet(); operation.die(); }
        });
        Watcher watcher = new Watcher(); h.service.startWatchingMode(OP_READ_CONTACTS, sibling.packageName, watcher);
        h.ops.startOperation(operation, OP_READ_CONTACTS, UID, sibling.packageName, null,
                false, false, null, false, 0, -1);
        java.util.concurrent.CountDownLatch blocked = new java.util.concurrent.CountDownLatch(1), release = new java.util.concurrent.CountDownLatch(1);
        ((java.util.concurrent.ScheduledThreadPoolExecutor)get(h.service, "mEvents")).execute(() -> {
            blocked.countDown();
            try { if (!release.await(10, TimeUnit.SECONDS)) throw new AssertionError("Generation callback barrier timed out"); }
            catch (InterruptedException failure) { Thread.currentThread().interrupt(); throw new AssertionError(failure); }
        });
        check(blocked.await(5, TimeUnit.SECONDS), "The lifecycle race holds only the explicit callback boundary");
        Object previousServices = field(type("Services"), "sLast").get(null);
        try {
            field(type("Services"), "sLast").set(null, serviceContexts.runtime(h.pm, h.atm, h.am));
            call(h.pm, "beginPackageRemoval", new Class<?>[]{ApkPackage.class}, h.owner);
            call(h.pm, "revokePackageCapabilities", new Class<?>[]{String.class}, NAME);
            h.pm.permissions().forgetPackage(NAME);
            call(h.pm, "remove", new Class<?>[]{String.class}, NAME);
            call(h.pm, "endPackageRemoval", new Class<?>[]{ApkPackage.class}, h.owner);
            check(exits.get() == 1 && laterExits.get() == 0 && !(Boolean)get(later, "dead"),
                    "Reentrant package replacement invalidates the old UID revocation principal before another exit");
            check(h.pm.permissions().checkPermission(sibling.packageName, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_GRANTED,
                    "A current requesting generation can receive a legitimate new grant during client reentry");
            release.countDown(); drain(h); drain(h); awaitCount(watcher.calls, 1);
            check(h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, sibling.packageName, null) == MODE_ALLOWED
                    && !h.ops.isOperationActive(OP_READ_CONTACTS, UID, sibling.packageName),
                    "Queued retirement callbacks cannot revive the old generation under its replacement's new grant");
            Object restored = restoredPermissions(h);
            check((Integer)call(restored, "runtimeOpMode", new Class<?>[]{int.class, int.class}, OP_READ_CONTACTS, UID) == MODE_ALLOWED,
                    "The retirement flush persists the newer reentrant grant, not an obsolete revoked snapshot");
        } finally {
            release.countDown(); field(type("Services"), "sLast").set(null, previousServices);
            h.service.stopWatchingMode(watcher); operation.die();
        }
        check(watcher.token.recipients.isEmpty() && operation.recipients.isEmpty(),
                "Generation races release the old operation and mode watcher death registrations");
    }

    private static void legacyEligibility() throws Exception {
        Harness h = new Harness(); requested(h.owner, 36, Manifest.permission.READ_CONTACTS);
        flags(h, Manifest.permission.READ_CONTACTS, PackageManager.MASK_PERMISSION_FLAGS_ALL, 0);
        h.pm.permissions().revokeRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0, "target scope");
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_DENIED,
                "The modern permission requester begins with an explicit denial");
        ApkPackage legacy = pkg("fixture.appops.scope.legacy", UID, (byte)7, 22);
        requested(legacy, 22, Manifest.permission.ANSWER_PHONE_CALLS);
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, legacy);
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_DENIED
                && h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_DENIED,
                "A nonrequesting legacy sibling cannot turn a modern UID denial into an automatic grant");
        check(h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, NAME, null) == MODE_IGNORED
                && h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, legacy.packageName, null) == MODE_IGNORED,
                "Raw AppOps shares the per-permission requesting-target decision across the UID");
        check(h.pm.permissions().getPermissionFlags(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0) == 0,
                "An unrelated legacy target does not supply an automatic permission review flag");
        flags(h, Manifest.permission.READ_CONTACTS, PackageManager.FLAG_PERMISSION_REVIEW_REQUIRED,
                PackageManager.FLAG_PERMISSION_REVIEW_REQUIRED);
        check(h.pm.permissions().getPermissionFlags(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0)
                == PackageManager.FLAG_PERMISSION_REVOKE_WHEN_REQUESTED,
                "An implicit flag uses the actual permission requester's modern eligibility");
        flags(h, Manifest.permission.READ_CONTACTS, PackageManager.MASK_PERMISSION_FLAGS_ALL, 0);
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0);
        check(h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_GRANTED
                && h.ops.checkOperationRaw(OP_READ_CONTACTS, UID, legacy.packageName, null) == MODE_ALLOWED,
                "A legitimate modern grant propagates to every admitted UID sibling");
        h.pm.permissions().revokeRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0, "target scope");
        check(h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_DENIED,
                "Revoking the modern grant is not overridden by the nonrequesting legacy sibling");

        PermissionInfo runtimeOnly = h.pm.permissions().getPermissionInfo(Manifest.permission.ANSWER_PHONE_CALLS, null, 0);
        check(runtimeOnly.isRuntime() && (runtimeOnly.protectionLevel & PermissionInfo.PROTECTION_FLAG_RUNTIME_ONLY) != 0,
                "The runtime-only fixture uses the pinned dangerous|runtime platform definition");
        check(h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.PERMISSION_DENIED
                && h.ops.checkOperationRaw(OP_ANSWER_PHONE_CALLS, UID, legacy.packageName, null) == MODE_IGNORED,
                "A runtime-only permission is not automatically granted to its legacy requester");
        check(h.pm.permissions().getPermissionFlags(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0) == 0,
                "An ungranted runtime-only permission has no automatic legacy review or user flags");
        h.pm.permissions().grantRuntimePermission(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0);
        h.ops.setUidMode(OP_ANSWER_PHONE_CALLS, UID, MODE_ALLOWED);
        check(h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.PERMISSION_DENIED
                && h.ops.checkOperationRaw(OP_ANSWER_PHONE_CALLS, UID, legacy.packageName, null) == MODE_IGNORED,
                "Neither a legacy runtime grant call nor an AppOps setter invents runtime-only authority");
        h.pm.permissions().updatePermissionFlags(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS,
                PackageManager.FLAG_PERMISSION_RESTRICTION_SYSTEM_EXEMPT, PackageManager.FLAG_PERMISSION_RESTRICTION_SYSTEM_EXEMPT,
                true, "default:0", 0);
        check(h.pm.permissions().getPermissionFlags(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0)
                == PackageManager.FLAG_PERMISSION_RESTRICTION_SYSTEM_EXEMPT,
                "Runtime-only legacy eligibility retains an explicit restriction exemption without supplying a grant");
        h.pm.permissions().updatePermissionFlags(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS,
                PackageManager.FLAG_PERMISSION_REVIEW_REQUIRED, PackageManager.FLAG_PERMISSION_REVIEW_REQUIRED, true, "default:0", 0);
        check(h.pm.permissions().getPermissionFlags(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0)
                == (PackageManager.FLAG_PERMISSION_RESTRICTION_SYSTEM_EXEMPT | PackageManager.FLAG_PERMISSION_REVOKE_WHEN_REQUESTED),
                "The flag API cannot report LEGACY_GRANTED review semantics for a runtime-only permission");
        h.pm.permissions().updatePermissionFlags(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS,
                PackageManager.MASK_PERMISSION_FLAGS_ALL, 0, true, "default:0", 0);

        requested(h.owner, 36, Manifest.permission.READ_CONTACTS, Manifest.permission.ANSWER_PHONE_CALLS);
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0);
        check(h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.PERMISSION_GRANTED
                && h.ops.checkOperationRaw(OP_ANSWER_PHONE_CALLS, UID, legacy.packageName, null) == MODE_ALLOWED,
                "A modern requester can receive an explicit runtime-only grant shared with its legacy UID sibling");
        h.asApp(() -> rejects(SecurityException.class, () -> h.pm.permissions().grantRuntimePermission(NAME,
                Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0)));
        h.ops.setUidMode(OP_ANSWER_PHONE_CALLS, UID, MODE_IGNORED);
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.PERMISSION_GRANTED
                && h.ops.checkOperationRaw(OP_ANSWER_PHONE_CALLS, UID, legacy.packageName, null) == MODE_IGNORED,
                "A legitimate runtime-only grant still obeys compatibility flags without losing its binary grant");
        h.ops.setUidMode(OP_ANSWER_PHONE_CALLS, UID, MODE_ALLOWED);
        check(h.ops.checkOperationRaw(OP_ANSWER_PHONE_CALLS, UID, legacy.packageName, null) == MODE_ALLOWED,
                "Clearing compatibility restores only the already granted runtime-only operation");
        h.pm.permissions().revokeRuntimePermission(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0, "legacy API");
        check(h.pm.permissions().checkPermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.PERMISSION_GRANTED,
                "The legacy package grant API leaves an existing modern runtime grant unchanged");
        h.pm.permissions().revokeRuntimePermission(NAME, Manifest.permission.ANSWER_PHONE_CALLS, "default:0", 0, "modern API");
        check(h.pm.permissions().checkPermission(legacy.packageName, Manifest.permission.ANSWER_PHONE_CALLS) == PackageManager.PERMISSION_DENIED
                && h.ops.checkOperationRaw(OP_ANSWER_PHONE_CALLS, UID, legacy.packageName, null) == MODE_IGNORED,
                "Modern revocation does not fall back to a runtime-only legacy grant");

        ApkPackage normalLegacy = pkg("fixture.appops.scope.requester", UID + 2, (byte)7, 22);
        requested(normalLegacy, 22, Manifest.permission.READ_CONTACTS);
        call(h.pm, "add", new Class<?>[]{ApkPackage.class}, normalLegacy);
        ApkPackage modernPeer = pkg("fixture.appops.scope.modern", UID + 2, (byte)7);
        requested(modernPeer, 36); call(h.pm, "add", new Class<?>[]{ApkPackage.class}, modernPeer);
        check(h.pm.permissions().checkPermission(modernPeer.packageName, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_GRANTED
                && h.ops.checkOperationRaw(OP_READ_CONTACTS, normalLegacy.uid(), modernPeer.packageName, null) == MODE_ALLOWED,
                "An actual legacy requester supplies its ordinary legacy grant to the shared UID");
        check(h.pm.permissions().getPermissionFlags(modernPeer.packageName, Manifest.permission.READ_CONTACTS, "default:0", 0)
                == PackageManager.FLAG_PERMISSION_REVIEW_REQUIRED,
                "A new ordinary legacy grant receives the platform review flag despite a modern nonrequester");
        h.ops.setUidMode(OP_READ_CONTACTS, normalLegacy.uid(), MODE_IGNORED);
        check(h.pm.permissions().checkPermission(modernPeer.packageName, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_GRANTED
                && h.ops.checkOperationRaw(OP_READ_CONTACTS, normalLegacy.uid(), modernPeer.packageName, null) == MODE_IGNORED,
                "The legitimate legacy grant retains compatibility revocation semantics");
        h.ops.setUidMode(OP_READ_CONTACTS, normalLegacy.uid(), MODE_ALLOWED);
        check(h.ops.checkOperationRaw(OP_READ_CONTACTS, normalLegacy.uid(), modernPeer.packageName, null) == MODE_ALLOWED,
                "Restoring legacy compatibility does not require a modern runtime grant");

        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.READ_CONTACTS, "default:0", 0);
        drain(h); drain(h);
        Watcher watcher = new Watcher(); h.service.startWatchingMode(OP_READ_CONTACTS, NAME, watcher);
        Token operation = new Token(); h.ops.startOperation(operation, OP_READ_CONTACTS, UID, NAME, null,
                false, false, null, false, 0, -1);
        try {
            call(h.pm, "beginPackageRemoval", new Class<?>[]{ApkPackage.class}, legacy);
            call(h.pm, "revokePackageCapabilities", new Class<?>[]{String.class}, legacy.packageName);
            h.pm.permissions().forgetPackage(legacy.packageName);
            call(h.pm, "remove", new Class<?>[]{String.class}, legacy.packageName);
            call(h.pm, "endPackageRemoval", new Class<?>[]{ApkPackage.class}, legacy);
            drain(h); drain(h); awaitCount(watcher.calls, 0);
            check(h.pm.permissions().checkPermission(NAME, Manifest.permission.READ_CONTACTS) == PackageManager.PERMISSION_GRANTED
                    && h.ops.isOperationActive(OP_READ_CONTACTS, UID, NAME),
                    "Retiring a nonrequesting legacy member preserves the modern grant, operation and watcher state");
            Object restored = restoredPermissions(h);
            check((Integer)call(restored, "runtimeOpMode", new Class<?>[]{int.class, int.class}, OP_READ_CONTACTS, UID) == MODE_ALLOWED
                    && (Integer)call(restored, "runtimeOpMode", new Class<?>[]{int.class, int.class}, OP_ANSWER_PHONE_CALLS, UID) == MODE_IGNORED,
                    "Durable UID policy preserves explicit grants and runtime-only denial across policy restart");
        } finally { h.service.stopWatchingMode(watcher); operation.die(); }
        check(watcher.token.recipients.isEmpty() && operation.recipients.isEmpty(),
                "Eligibility and nonrequester retirement checks release their real observer and operation registrations");
    }
    private static AppOpsService persistent(Harness h, File file) throws Exception {
        AppOpsService service = (AppOpsService)make(AppOpsService.class, new Class<?>[]{PackageManagerService.class, File.class}, h.pm, file);
        Supplier<Object> states = () -> { try { return call(h.am, "appOpsUidStates", new Class<?>[0]); } catch (Exception e) { throw new AssertionError(e); } };
        call(service, "attach", new Class<?>[]{type("CallerIdentity"), Supplier.class}, get(h.am, "mCallers"), states);
        return service;
    }

    private static void protectedCameraAttribution(Harness h) throws Exception {
        Token restriction = new Token();
        h.ops.setUserRestriction(OP_CAMERA, true, restriction, 0,
                new android.os.PackageTagsList.Builder().add(NAME, "one").build());
        Class<?>[] signature = {ApkPackage.class, String.class, java.util.function.IntSupplier.class};
        java.util.function.IntSupplier active = () -> UID_STATE_TOP;
        Object admitted = call(h.service, "startCameraDelivery", signature, h.owner, "one", active);
        check(admitted != null && (boolean)call(admitted, "check", new Class<?>[0]),
                "Protected camera session keeps the admitted tag for repeated policy checks");
        check(call(h.service, "startCameraDelivery", signature, h.owner, "unlisted", active) == null,
                "Undeclared camera tag cannot claim the tag exemption");
        h.ops.setUserRestriction(OP_CAMERA, true, restriction, 0, null);
        check(!(boolean)call(admitted, "check", new Class<?>[0]),
                "Replacing the restriction ends the tagged camera delivery");
        var attributed = h.ops.getOpsForPackage(UID, NAME, new int[]{OP_CAMERA}).get(0).getOps().get(0)
                .getAttributedOpEntries();
        check(attributed.containsKey("one") && attributed.containsKey(null) && !attributed.containsKey("unlisted"),
                "Protected camera records the declared attribution and normalizes undeclared tags");
        restriction.die();
    }
    private static Object cameraFixtureDevice(String id) throws Exception {
        Class<?> deviceClass = Class.forName("com.gesher.server.WindowsCamera$Device");
        Constructor<?> constructor = deviceClass.getDeclaredConstructor(String.class, String.class,
                List.class, boolean.class);
        constructor.setAccessible(true);
        return constructor.newInstance("appops-camera-" + id, "AppOps camera fixture " + id,
                List.of(new android.util.Size(320, 240)), false);
    }

    /** An app's android.hardware.Camera with its real event handler and error callback. */
    private static Camera appCamera(android.os.Looper looper, Camera.ErrorCallback callback) throws Exception {
        Camera camera = (Camera)UNSAFE.allocateInstance(Camera.class);
        Class<?> handlerType = Class.forName("android.hardware.Camera$EventHandler");
        Constructor<?> handler = null;
        for (Constructor<?> candidate : handlerType.getDeclaredConstructors()) {
            if (candidate.getParameterCount() == 3) handler = candidate;
        }
        check(handler != null, "Camera.EventHandler(Camera, Camera, Looper) exists");
        handler.setAccessible(true);
        field(Camera.class, "mEventHandler").set(camera, handler.newInstance(camera, camera, looper));
        // The detailed callback receives the service's error code unchanged; the public
        // ErrorCallback sees CAMERA_ERROR_DISABLED as CAMERA_ERROR_EVICTED, as on Android.
        Method detailed = Camera.class.getDeclaredMethod("setDetailedErrorCallback", Camera.ErrorCallback.class);
        detailed.setAccessible(true);
        detailed.invoke(camera, callback);
        return camera;
    }

    /**
     * The production revocation path a backgrounded app sees: the real AppOps policy commits
     * the UID's background transition after the settle interval, notifies the camera
     * clients' WATCH_FOREGROUND_CHANGES watchers asynchronously, and each client delivers
     * its disabled error through the app-facing callback.
     */
    @SuppressWarnings("unchecked")
    private static void cameraRevocation() throws Exception {
        Harness h = new Harness(android.os.Process.myUid(), android.os.Process.myPid(), null);
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.CAMERA, "default:0", 0);
        check(h.ops.checkOperationRaw(OP_CAMERA, h.uid, NAME, null) == MODE_FOREGROUND,
                "Camera access is foreground-only for the app under test");
        Field manager = field(ActivityThread.class, "sPackageManager");
        Field current = field(ActivityThread.class, "sCurrentActivityThread");
        Object oldManager = manager.get(null), oldThread = current.get(null);
        java.util.Map<String, IBinder> registry =
                (java.util.Map<String, IBinder>)field(ServiceManager.class, "sCache").get(null);
        Binder opsBinder = new Binder();
        opsBinder.attachInterface(h.service, IAppOpsService.class.getName());
        IBinder oldOps = registry.put(Context.APP_OPS_SERVICE, opsBinder);
        CameraService cameras = CameraService.get();
        Field devices = field(CameraService.class, "mDevices");
        Object oldDevices = devices.get(cameras);
        android.os.HandlerThread events = new android.os.HandlerThread("appops-camera-events");
        events.start();
        ICameraDeviceUser camera2 = null;
        Camera legacy = null;
        try {
            manager.set(null, h.pm);
            Object thread = UNSAFE.allocateInstance(ActivityThread.class);
            Class<?> boundClass = Class.forName("android.app.ActivityThread$AppBindData");
            Object bound = UNSAFE.allocateInstance(boundClass);
            android.content.pm.ApplicationInfo application = new android.content.pm.ApplicationInfo();
            application.packageName = NAME; application.uid = h.uid;
            field(boundClass, "appInfo").set(bound, application);
            field(ActivityThread.class, "mBoundApplication").set(thread, bound);
            current.set(null, thread);
            devices.set(cameras, List.of(cameraFixtureDevice("0"), cameraFixtureDevice("1")));

            h.visible(true);
            check(h.ops.checkOperation(OP_CAMERA, h.uid, NAME) == MODE_ALLOWED, "A visible app may use the camera");
            java.util.concurrent.CountDownLatch camera2Error = new java.util.concurrent.CountDownLatch(1);
            AtomicInteger camera2Code = new AtomicInteger(-1);
            AttributionSourceState attribution = new AttributionSourceState();
            attribution.uid = ICameraService.USE_CALLING_UID; attribution.pid = ICameraService.USE_CALLING_PID;
            attribution.packageName = NAME;
            camera2 = cameras.connectDevice(new ICameraDeviceCallbacks.Default() {
                @Override public void onDeviceError(int error, CaptureResultExtras extras) {
                    camera2Code.compareAndSet(-1, error); camera2Error.countDown();
                }
            }, "0", 0, 36, null, attribution, 0, false);
            check(camera2 != null, "Camera2 opens while the app is visible");

            java.util.concurrent.CountDownLatch legacyError = new java.util.concurrent.CountDownLatch(1);
            AtomicInteger legacyCode = new AtomicInteger(-1);
            legacy = appCamera(events.getLooper(), (error, source) -> {
                legacyCode.compareAndSet(-1, error); legacyError.countDown();
            });
            check(LegacyCamera.setup(legacy, new java.lang.ref.WeakReference<>(legacy), 1) == 0,
                    "The legacy camera opens while the app is visible");

            // The app leaves the foreground; ActivityTaskManagerService reports the change.
            h.visible(false);
            call(h.service, "requestUidStateRefresh", new Class<?>[0]);
            check(camera2Error.await(15, TimeUnit.SECONDS)
                            && camera2Code.get() == ICameraDeviceCallbacks.ERROR_CAMERA_DISABLED,
                    "Camera2 reports ERROR_CAMERA_DISABLED after the background transition, got " + camera2Code.get());
            check(legacyError.await(15, TimeUnit.SECONDS) && legacyCode.get() == Camera.CAMERA_ERROR_DISABLED,
                    "The legacy camera reports CAMERA_ERROR_DISABLED after the background transition, got " + legacyCode.get());
            check(!LegacyCamera.previewEnabled(legacy), "A disabled legacy camera has no preview");
            LegacyCamera.stopPreview(legacy);
            check(((java.util.Map<?, ?>)field(CameraService.class, "mOpen").get(cameras)).isEmpty(),
                    "The background transition retires the Camera2 owner");
        } finally {
            if (legacy != null) LegacyCamera.release(legacy);
            if (camera2 != null) camera2.disconnect();
            events.quitSafely();
            if (oldOps == null) registry.remove(Context.APP_OPS_SERVICE); else registry.put(Context.APP_OPS_SERVICE, oldOps);
            manager.set(null, oldManager);
            current.set(null, oldThread);
            devices.set(cameras, oldDevices);
        }
    }
    private static final class NotedLog extends com.android.internal.app.IAppOpsNotedCallback.Default {
        final Token token = new Token(); final List<String> events = new java.util.concurrent.CopyOnWriteArrayList<>();
        @Override public IBinder asBinder() { return token; }
        @Override public void opNoted(int op, int uid, String name, String tag, int device, int flags, int mode) {
            if (uid == UID) events.add(op + ":" + mode + ":" + flags);
        }
    }
    private static final class ActiveLog extends com.android.internal.app.IAppOpsActiveCallback.Default {
        final Token token = new Token(); final List<String> events = new java.util.concurrent.CopyOnWriteArrayList<>();
        @Override public IBinder asBinder() { return token; }
        @Override public void opActiveChanged(int op, int uid, String name, String tag, int device, boolean active,
                int attributionFlags, int chain) {
            events.add(uid + ":" + op + ":" + active);
        }
    }
    private static AppOpsManager.OpEntry entry(Harness h, int uid, String name, int op) throws Exception {
        var packages = h.ops.getOpsForPackage(uid, name, new int[]{op});
        return packages == null ? null : packages.get(0).getOps().get(0);
    }

    /**
     * F08: each of the five modes through checkOp/unsafeCheckOpRaw, noteOp and startOp, as package
     * and as UID modes, with the history and observer records Android 16 AppOpsService makes.
     * AppOpsManager (unmodified AOSP) turns MODE_ERRORED from these results into its
     * SecurityException and returns the other modes from its *NoThrow variants.
     */
    private static void modeMatrix() throws Exception {
        Harness h = new Harness();
        int[] modes = {MODE_ALLOWED, MODE_IGNORED, MODE_ERRORED, MODE_DEFAULT, MODE_FOREGROUND};
        // One switch operation per mode, so each history record belongs to one mode.
        int[] ops = {OP_VIBRATE, OP_WAKE_LOCK, OP_TOAST_WINDOW, OP_TAKE_MEDIA_BUTTONS, OP_WRITE_CLIPBOARD};
        for (int op : ops) {
            check(AppOpsManager.opToSwitch(op) == op && AppOpsManager.opToDefaultMode(op) == MODE_ALLOWED,
                    "Matrix operation " + op + " is its own switch with an allowed default");
        }
        NotedLog noted = new NotedLog(); ActiveLog active = new ActiveLog(); Watcher changes = new Watcher();
        h.service.startWatchingNoted(ops, noted); h.service.startWatchingActive(ops, active);
        h.service.startWatchingMode(OP_NONE, NAME, changes);
        List<String> expectedNotes = new ArrayList<>(), expectedActive = new ArrayList<>();
        // The registered process is cached: MODE_FOREGROUND evaluates to MODE_IGNORED.
        for (int i = 0; i < modes.length; i++) {
            int op = ops[i], mode = modes[i];
            int effective = mode == MODE_FOREGROUND ? MODE_IGNORED : mode;
            h.ops.setMode(op, UID, NAME, mode);
            check(h.ops.checkOperationRaw(op, UID, NAME, null) == mode, "unsafeCheckOpRaw returns the raw mode " + mode);
            check(h.ops.checkOperation(op, UID, NAME) == effective, "checkOp evaluates mode " + mode + " for a cached UID");
            long before = System.currentTimeMillis();
            SyncNotedAppOp note = h.ops.noteOperation(op, UID, NAME, "one", false, null, false);
            check(note.getOpMode() == effective && "one".equals(note.getAttributionTag()) && NAME.equals(note.getPackageName()),
                    "noteOp returns mode " + effective + " for raw mode " + mode);
            expectedNotes.add(op + ":" + effective + ":" + OP_FLAG_SELF);
            AppOpsManager.OpEntry record = entry(h, UID, NAME, op);
            check(record != null && record.getMode() == mode, "Statistics report the raw mode " + mode);
            check(effective == MODE_ALLOWED
                    ? record.getLastAccessTime(OP_FLAG_SELF) >= before && record.getLastRejectTime(OP_FLAGS_ALL) == -1
                    : record.getLastAccessTime(OP_FLAGS_ALL) == -1 && record.getLastRejectTime(OP_FLAG_SELF) >= before,
                    "noteOp records an access only for an allowed mode, otherwise a rejection (mode " + mode + ")");
            Token token = new Token();
            SyncNotedAppOp started = h.ops.startOperation(token, op, UID, NAME, "one", false, false, null, false, 0,
                    ATTRIBUTION_CHAIN_ID_NONE);
            check(started.getOpMode() == effective, "startOp returns mode " + effective + " for raw mode " + mode);
            check(h.ops.isOperationActive(op, UID, NAME) == (effective == MODE_ALLOWED)
                    && token.recipients.size() == (effective == MODE_ALLOWED ? 1 : 0),
                    "Only an accepted start is active and holds a client death registration (mode " + mode + ")");
            if (effective == MODE_ALLOWED) expectedActive.add(UID + ":" + op + ":true");
            if (mode == MODE_DEFAULT) {
                check(h.ops.startOperation(token, op, UID, NAME, "one", true, false, null, false, 0,
                        ATTRIBUTION_CHAIN_ID_NONE).getOpMode() == MODE_ALLOWED && h.ops.isOperationActive(op, UID, NAME),
                        "startIfModeDefault starts an explicit MODE_DEFAULT");
                expectedActive.add(UID + ":" + op + ":true");
            }
            h.ops.finishOperation(token, op, UID, NAME, "one");
            if (expectedActive.size() % 2 == 1) expectedActive.add(UID + ":" + op + ":false");
            check(!h.ops.isOperationActive(op, UID, NAME) && token.recipients.isEmpty(),
                    "finishOp balances the start and releases its client (mode " + mode + ")");
        }
        awaitCount(changes.calls, 4);  // MODE_ALLOWED is the default and changes nothing.

        // An app-op permission's MODE_DEFAULT is resolved through the permission itself
        // (PermissionChecker.checkAppOpPermission); the fixture does not hold SYSTEM_ALERT_WINDOW.
        // A preflight reads the raw mode; a delivery notes the evaluated mode of the cached UID.
        AttributionSourceState own = h.source(h.owner, new Token());
        int[] preflight = {PERMISSION_GRANTED, PERMISSION_HARD_DENIED, PERMISSION_HARD_DENIED, PERMISSION_HARD_DENIED, PERMISSION_GRANTED};
        int[] delivered = {PERMISSION_GRANTED, PERMISSION_HARD_DENIED, PERMISSION_HARD_DENIED, PERMISSION_HARD_DENIED, PERMISSION_HARD_DENIED};
        for (int i = 0; i < modes.length; i++) {
            int mode = modes[i], index = i;
            h.ops.setMode(OP_SYSTEM_ALERT_WINDOW, UID, NAME, mode);
            check(h.checker.checkPermission(Manifest.permission.SYSTEM_ALERT_WINDOW, own, null, false, false, false, OP_NONE)
                    == preflight[i], "App-op permission preflight for raw mode " + mode);
            h.asApp(() -> check(h.checker.checkPermission(Manifest.permission.SYSTEM_ALERT_WINDOW, own, "overlay", true,
                    false, false, OP_NONE) == delivered[index], "App-op permission delivery for mode " + mode));
        }
        h.ops.setMode(OP_SYSTEM_ALERT_WINDOW, UID, NAME, AppOpsManager.opToDefaultMode(OP_SYSTEM_ALERT_WINDOW));

        // MODE_FOREGROUND follows the real process state: a resumed activity makes it allowed.
        h.visible(true);
        int foreground = ops[4];
        check(h.ops.checkOperationRaw(foreground, UID, NAME, null) == MODE_FOREGROUND
                && h.ops.checkOperation(foreground, UID, NAME) == MODE_ALLOWED,
                "A top UID evaluates MODE_FOREGROUND as allowed while the raw mode stays foreground");
        check(h.ops.noteOperation(foreground, UID, NAME, null, false, null, false).getOpMode() == MODE_ALLOWED,
                "A top UID's foreground note is allowed");
        expectedNotes.add(foreground + ":" + MODE_ALLOWED + ":" + OP_FLAG_SELF);
        Token token = new Token();
        check(h.ops.startOperation(token, foreground, UID, NAME, null, false, false, null, false, 0,
                ATTRIBUTION_CHAIN_ID_NONE).getOpMode() == MODE_ALLOWED && h.ops.isOperationActive(foreground, UID, NAME),
                "A top UID's foreground start is allowed and active");
        h.ops.finishOperation(token, foreground, UID, NAME, null);
        expectedActive.add(UID + ":" + foreground + ":true"); expectedActive.add(UID + ":" + foreground + ":false");
        drain(h);
        check(noted.events.equals(expectedNotes), "startWatchingNoted reports each note's mode: expected "
                + expectedNotes + ", got " + noted.events);
        check(active.events.equals(expectedActive), "startWatchingActive reports accepted starts only: expected "
                + expectedActive + ", got " + active.events);

        // UID modes: a nondefault UID mode takes precedence over the package mode.
        for (int op : ops) h.ops.setMode(op, UID, NAME, MODE_ALLOWED);
        for (int i = 0; i < modes.length; i++) {
            int op = ops[i], mode = modes[i];
            int effective = mode == MODE_FOREGROUND ? MODE_ALLOWED : mode;  // still top
            h.ops.setUidMode(op, UID, mode);
            check(h.ops.checkOperationRaw(op, UID, NAME, null) == mode && h.ops.checkOperation(op, UID, NAME) == effective
                    && h.ops.noteOperation(op, UID, NAME, null, false, null, false).getOpMode() == effective,
                    "UID mode " + mode + " is returned by check, raw check and note");
            Token uidToken = new Token();
            int result = h.ops.startOperation(uidToken, op, UID, NAME, null, mode == MODE_DEFAULT, false, null, false, 0,
                    ATTRIBUTION_CHAIN_ID_NONE).getOpMode();
            check(result == (mode == MODE_DEFAULT ? MODE_ALLOWED : effective), "UID mode " + mode + " start result " + result);
            h.ops.finishOperation(uidToken, op, UID, NAME, null);
            h.ops.setUidMode(op, UID, MODE_ALLOWED);
        }
        h.ops.setMode(OP_VIBRATE, UID, NAME, MODE_IGNORED);
        check(h.ops.checkOperation(OP_VIBRATE, UID, NAME) == MODE_IGNORED,
                "A UID mode equal to the default leaves the package mode in force");
        h.ops.setMode(OP_VIBRATE, UID, NAME, MODE_ALLOWED);

        // An observer's death retires its registration; later events are not attempted.
        drain(h);
        noted.token.die();
        h.ops.noteOperation(OP_VIBRATE, UID, NAME, null, false, null, false);
        drain(h);
        check(noted.events.size() == expectedNotes.size() + modes.length
                && !((java.util.Map<?, ?>)get(h.service, "mEventWatchers")).containsKey(noted.token),
                "A dead noted-op observer is removed and receives nothing further");
        h.service.stopWatchingActive(active); h.service.stopWatchingMode(changes);
        check(active.token.recipients.isEmpty() && changes.token.recipients.isEmpty(), "Matrix observers release their registrations");
    }

    /** F08: proxy trust, the untrusted proxy's own note, AOSP's failure identities and chain trust. */
    private static void proxyAttribution() throws Exception {
        Harness h = new Harness();
        AsyncWatcher proxyNotes = new AsyncWatcher();
        h.service.startWatchingAsyncNoted(NAME, proxyNotes);
        Token receiverToken = new Token();
        AttributionSourceState receiver = h.source(h.peer, receiverToken); receiver.attributionTag = "two";
        receiver.token = h.pm.permissions().registerAttributionSource(receiver);
        AttributionSourceState chain = h.source(h.owner, new Token()); chain.next = new AttributionSourceState[]{receiver};
        chain.token = h.pm.permissions().registerAttributionSource(chain);

        // The proxy app itself, without UPDATE_APP_OPS_STATS, is an untrusted proxy.
        h.asApp(() -> check(h.ops.noteProxyOperationWithState(OP_VIBRATE, chain, false, "proxied read", false, false)
                .getOpMode() == MODE_ALLOWED, "An untrusted proxy note is allowed"));
        drain(h);
        AppOpsManager.OpEntry proxy = entry(h, UID, NAME, OP_VIBRATE), proxied = entry(h, UID + 1, PEER, OP_VIBRATE);
        check(proxy.getLastAccessTime(OP_FLAG_UNTRUSTED_PROXY) > 0 && proxy.getLastAccessTime(OP_FLAG_TRUSTED_PROXY) == -1
                && proxied.getLastAccessTime(OP_FLAG_UNTRUSTED_PROXIED) > 0
                && proxied.getLastAccessTime(OP_FLAG_TRUSTED_PROXIED) == -1,
                "An untrusted proxy and its receiver record untrusted proxy flags");
        AppOpsManager.OpEventProxyInfo info = proxied.getLastProxyInfo(OP_FLAG_UNTRUSTED_PROXIED);
        check(info != null && info.getUid() == UID && NAME.equals(info.getPackageName()) && "one".equals(info.getAttributionTag())
                && proxied.getAttributedOpEntries().containsKey("two"),
                "The receiver's record names the proxy and keeps the receiver's own attribution");
        check(proxyNotes.messages.equals(List.of("proxy proxied read")),
                "AOSP tells an untrusted proxy about its own access: " + proxyNotes.messages);

        // The receiver noting through a registered chain blames itself: a trusted proxy.
        asCaller(UID + 1, PID + 1, () -> check(h.ops.noteProxyOperationWithState(OP_WAKE_LOCK, chain, false, "self",
                false, false).getOpMode() == MODE_ALLOWED, "A self-blaming registered proxy note is allowed"));
        drain(h);
        check(entry(h, UID, NAME, OP_WAKE_LOCK).getLastAccessTime(OP_FLAG_TRUSTED_PROXY) > 0
                && entry(h, UID + 1, PEER, OP_WAKE_LOCK).getLastAccessTime(OP_FLAG_TRUSTED_PROXIED) > 0
                && proxyNotes.messages.size() == 1,
                "Self blame records trusted proxy flags and makes no proxy note");

        // A trusted caller's attribution chain marked ATTRIBUTION_FLAG_TRUSTED makes the proxy trusted.
        Token client = new Token();
        check(h.ops.startProxyOperationWithState(client, OP_TOAST_WINDOW, chain, false, false, "chain", false, false,
                ATTRIBUTION_FLAG_ACCESSOR | ATTRIBUTION_FLAG_TRUSTED, ATTRIBUTION_FLAG_RECEIVER | ATTRIBUTION_FLAG_TRUSTED, 41)
                .getOpMode() == MODE_ALLOWED, "A trusted chain starts");
        check(entry(h, UID, NAME, OP_TOAST_WINDOW).getLastAccessTime(OP_FLAG_TRUSTED_PROXY) > 0
                && entry(h, UID + 1, PEER, OP_TOAST_WINDOW).getLastAccessTime(OP_FLAG_TRUSTED_PROXIED) > 0,
                "A trusted attribution chain records trusted proxy flags");
        h.ops.finishProxyOperationWithState(client, OP_TOAST_WINDOW, chain, false);
        for (int chainId : new int[]{42, ATTRIBUTION_CHAIN_ID_NONE}) {
            int op = chainId == 42 ? OP_TAKE_MEDIA_BUTTONS : OP_WRITE_CLIPBOARD;
            int flags = chainId == 42 ? ATTRIBUTION_FLAGS_NONE : ATTRIBUTION_FLAG_TRUSTED;
            check(h.ops.startProxyOperationWithState(client, op, chain, false, false, "chain " + chainId, false, false,
                    flags, flags, chainId).getOpMode() == MODE_ALLOWED, "An untrusted chain starts");
            check(entry(h, UID, NAME, op).getLastAccessTime(OP_FLAG_UNTRUSTED_PROXY) > 0
                    && entry(h, UID + 1, PEER, op).getLastAccessTime(OP_FLAG_UNTRUSTED_PROXIED) > 0,
                    "Without a trusted chain flag and chain ID the proxy stays untrusted (chain " + chainId + ")");
            h.ops.finishProxyOperationWithState(client, op, chain, false);
        }
        drain(h);
        check(proxyNotes.messages.equals(List.of("proxy proxied read", "proxy chain 42", "proxy chain -1")),
                "Only untrusted proxy starts are reported to the proxy: " + proxyNotes.messages);
        check(client.recipients.isEmpty() && !h.ops.isOperationActive(OP_TAKE_MEDIA_BUTTONS, UID + 1, PEER),
                "Finished proxy starts release both participants and the client");

        // An untrusted app cannot make itself a trusted proxy by passing ATTRIBUTION_FLAG_TRUSTED
        // with a chain ID: only a trusted caller's flag counts (AOSP isCallerAndAttributionTrusted).
        AttributionSourceState forged = h.source(h.owner, new Token());
        forged.next = new AttributionSourceState[]{h.source(h.peer, new Token())};
        Token appClient = new Token();
        long forgedAt = System.currentTimeMillis();
        h.asApp(() -> {
            SyncNotedAppOp started = h.ops.startProxyOperationWithState(appClient, OP_WRITE_CLIPBOARD, forged, false, false,
                    "forged", false, false, ATTRIBUTION_FLAG_ACCESSOR | ATTRIBUTION_FLAG_TRUSTED,
                    ATTRIBUTION_FLAG_RECEIVER | ATTRIBUTION_FLAG_TRUSTED, 43);
            check(started.getOpMode() == MODE_ALLOWED, "An app's own proxy start runs: " + started.getOpMode()
                    + " for " + started.getPackageName());
        });
        AppOpsManager.OpEntry forgedProxy = entry(h, UID, NAME, OP_WRITE_CLIPBOARD);
        AppOpsManager.OpEntry forgedReceiver = entry(h, UID + 1, PEER, OP_WRITE_CLIPBOARD);
        check(forgedProxy.getLastAccessTime(OP_FLAG_UNTRUSTED_PROXY) >= forgedAt && forgedProxy.getLastAccessTime(OP_FLAG_TRUSTED_PROXY) == -1
                && forgedReceiver.getLastAccessTime(OP_FLAG_UNTRUSTED_PROXIED) >= forgedAt
                && forgedReceiver.getLastAccessTime(OP_FLAG_TRUSTED_PROXIED) == -1,
                "An untrusted caller's ATTRIBUTION_FLAG_TRUSTED leaves the proxy untrusted");
        h.asApp(() -> h.ops.finishProxyOperationWithState(appClient, OP_WRITE_CLIPBOARD, forged, false));
        drain(h);
        check(proxyNotes.messages.equals(List.of("proxy proxied read", "proxy chain 42", "proxy chain -1", "proxy forged"))
                && appClient.recipients.isEmpty(),
                "The untrusted proxy is told about its own access and releases its client: " + proxyNotes.messages);

        // A failing proxy: AOSP's note answers for the receiver, its start for the proxy.
        h.ops.setMode(OP_VIBRATE, UID, NAME, MODE_IGNORED);
        SyncNotedAppOp note = h.ops.noteProxyOperationWithState(OP_VIBRATE, chain, false, "denied", false, false);
        SyncNotedAppOp start = h.ops.startProxyOperationWithState(client, OP_VIBRATE, chain, false, false, "denied",
                false, false, 0, 0, ATTRIBUTION_CHAIN_ID_NONE);
        check(note.getOpMode() == MODE_IGNORED && PEER.equals(note.getPackageName())
                && start.getOpMode() == MODE_IGNORED && NAME.equals(start.getPackageName()),
                "A rejected proxy yields AOSP's result identities: note " + note.getPackageName() + ", start " + start.getPackageName());
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME) && !h.ops.isOperationActive(OP_VIBRATE, UID + 1, PEER)
                && client.recipients.isEmpty(), "A rejected proxy starts neither participant");
        h.ops.setMode(OP_VIBRATE, UID, NAME, MODE_ALLOWED);
        // A receiver whose mode is the explicit default is started only with startIfModeDefault.
        h.ops.setMode(OP_VIBRATE, UID + 1, PEER, MODE_DEFAULT);
        check(h.ops.startProxyOperationWithState(client, OP_VIBRATE, chain, false, false, null, false, false, 0, 0,
                ATTRIBUTION_CHAIN_ID_NONE).getOpMode() == MODE_DEFAULT && !h.ops.isOperationActive(OP_VIBRATE, UID, NAME),
                "A receiver's MODE_DEFAULT rejects the proxy start without startIfModeDefault");
        check(h.ops.startProxyOperationWithState(client, OP_VIBRATE, chain, true, false, null, false, false, 0, 0,
                ATTRIBUTION_CHAIN_ID_NONE).getOpMode() == MODE_ALLOWED && h.ops.isOperationActive(OP_VIBRATE, UID, NAME)
                && h.ops.isOperationActive(OP_VIBRATE, UID + 1, PEER), "startIfModeDefault starts both participants");
        client.die();
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME) && !h.ops.isOperationActive(OP_VIBRATE, UID + 1, PEER),
                "The proxy client's death ends both participants");
        h.ops.setMode(OP_VIBRATE, UID + 1, PEER, MODE_ALLOWED);
        h.service.stopWatchingAsyncNoted(NAME, proxyNotes);
    }

    /**
     * F08: Android 16 finishes every operation of a UID whose last process died, whichever client
     * token started it (finish_running_ops_for_killed_packages), and each later link of its chains.
     */
    private static void uidProcessDeath() throws Exception {
        Harness h = new Harness();
        // The peer UID has a live process of its own, so its operations' survival below is a
        // real observation of a living UID, not of a UID that never had a process.
        Object peerProcess = h.addProcess(h.peer, PID + 1, PEER);
        ActiveLog active = new ActiveLog();
        h.service.startWatchingActive(new int[]{OP_VIBRATE, OP_WAKE_LOCK, OP_TOAST_WINDOW}, active);
        // A server-side token never dies with the application (CameraService's capture token).
        Token server = new Token(), early = new Token(), unrelated = new Token();
        check(h.ops.startOperation(server, OP_VIBRATE, UID, NAME, "one", false, false, null, false, 0,
                ATTRIBUTION_CHAIN_ID_NONE).getOpMode() == MODE_ALLOWED, "The owner's server-held start runs");
        h.ops.startOperation(server, OP_VIBRATE, UID, NAME, "one", false, false, null, false, 0, ATTRIBUTION_CHAIN_ID_NONE);
        AttributionSourceState chain = h.source(h.owner, server), receiver = h.source(h.peer, new Token());
        chain.next = new AttributionSourceState[]{receiver};
        check(h.ops.startProxyOperationWithState(server, OP_WAKE_LOCK, chain, false, false, null, false, false,
                ATTRIBUTION_FLAG_ACCESSOR, ATTRIBUTION_FLAG_RECEIVER, 51).getOpMode() == MODE_ALLOWED,
                "The owner's chain to the peer runs");
        check(h.ops.startOperation(early, OP_TOAST_WINDOW, UID + 1, PEER, null, false, false, null, false,
                ATTRIBUTION_FLAG_ACCESSOR, 52).getOpMode() == MODE_ALLOWED
                && h.ops.startOperation(server, OP_TOAST_WINDOW, UID, NAME, null, false, false, null, false,
                ATTRIBUTION_FLAG_RECEIVER, 52).getOpMode() == MODE_ALLOWED, "A chain whose peer link started first runs");
        check(h.ops.startOperation(unrelated, OP_VIBRATE, UID + 1, PEER, null, false, false, null, false, 0,
                ATTRIBUTION_CHAIN_ID_NONE).getOpMode() == MODE_ALLOWED, "An unrelated peer operation runs");
        check(h.ops.isOperationActive(OP_VIBRATE, UID, NAME) && h.ops.isOperationActive(OP_WAKE_LOCK, UID + 1, PEER),
                "Every start is active while the owner's process lives");

        set(h.process, "dead", true);  // The UID's only process exits.
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME) && !h.ops.isOperationActive(OP_WAKE_LOCK, UID, NAME)
                && !h.ops.isOperationActive(OP_TOAST_WINDOW, UID, NAME),
                "Every operation of the dead UID ends, including nested and server-held starts");
        check(!h.ops.isOperationActive(OP_WAKE_LOCK, UID + 1, PEER), "A chain link started after the dead UID's link ends");
        check(h.ops.isOperationActive(OP_TOAST_WINDOW, UID + 1, PEER) && h.ops.isOperationActive(OP_VIBRATE, UID + 1, PEER),
                "Earlier chain links and unrelated operations of a living UID continue");
        check(server.recipients.isEmpty() && early.recipients.size() == 1 && unrelated.recipients.size() == 1,
                "Only the emptied client releases its death registration");
        drain(h);
        check(active.events.contains(UID + ":" + OP_VIBRATE + ":false") && active.events.contains((UID + 1) + ":" + OP_WAKE_LOCK + ":false")
                && !active.events.contains((UID + 1) + ":" + OP_TOAST_WINDOW + ":false"),
                "Active observers see exactly the retired operations end: " + active.events);

        set(h.process, "dead", false);  // A new process of the UID does not resurrect them.
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME), "Retired operations stay finished for the UID's next process");
        h.ops.finishOperation(server, OP_VIBRATE, UID, NAME, "one");  // A late finish is harmless.
        check(h.ops.startOperation(server, OP_VIBRATE, UID, NAME, "one", false, false, null, false, 0,
                ATTRIBUTION_CHAIN_ID_NONE).getOpMode() == MODE_ALLOWED && h.ops.isOperationActive(OP_VIBRATE, UID, NAME),
                "The UID's next process starts operations normally");
        h.ops.finishOperation(server, OP_VIBRATE, UID, NAME, "one");
        h.ops.finishOperation(early, OP_TOAST_WINDOW, UID + 1, PEER, null);
        h.ops.finishOperation(unrelated, OP_VIBRATE, UID + 1, PEER, null);
        check(server.recipients.isEmpty() && early.recipients.isEmpty() && unrelated.recipients.isEmpty(),
                "Balanced finishes release every client");

        // A second live process of the UID keeps the UID's operations when one process dies.
        Object second = h.addProcess(h.owner, PID + 2, NAME + ":second");
        Token survivor = new Token(), peerSurvivor = new Token();
        check(h.ops.startOperation(survivor, OP_VIBRATE, UID, NAME, null, false, false, null, false, 0,
                ATTRIBUTION_CHAIN_ID_NONE).getOpMode() == MODE_ALLOWED
                && h.ops.startOperation(peerSurvivor, OP_WAKE_LOCK, UID + 1, PEER, null, false, false, null, false, 0,
                ATTRIBUTION_CHAIN_ID_NONE).getOpMode() == MODE_ALLOWED, "Owner and peer operations run");
        set(h.process, "dead", true);
        check(h.ops.isOperationActive(OP_VIBRATE, UID, NAME) && survivor.recipients.size() == 1,
                "A UID with another live process keeps its operations when one of its processes dies");
        set(second, "dead", true);
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME) && survivor.recipients.isEmpty(),
                "The UID's operations end with its last live process");
        check(h.ops.isOperationActive(OP_WAKE_LOCK, UID + 1, PEER) && peerSurvivor.recipients.size() == 1,
                "The peer UID, whose process lives, keeps its operation");

        // TOP -> dead: a foreground UID's death ends its operations at once, without the
        // foreground settle interval that a TOP -> cached downgrade waits for.
        set(h.process, "dead", false);
        h.ops.setMode(OP_WRITE_CLIPBOARD, UID, NAME, MODE_FOREGROUND);
        h.visible(true);
        Token top = new Token();
        check(h.ops.checkOperation(OP_WRITE_CLIPBOARD, UID, NAME) == MODE_ALLOWED
                && h.ops.startOperation(top, OP_VIBRATE, UID, NAME, null, false, false, null, false, 0,
                ATTRIBUTION_CHAIN_ID_NONE).getOpMode() == MODE_ALLOWED, "A top UID's operation runs");
        set(h.process, "dead", true);
        check(!h.ops.isOperationActive(OP_VIBRATE, UID, NAME) && top.recipients.isEmpty()
                && h.ops.checkOperation(OP_WRITE_CLIPBOARD, UID, NAME) == MODE_IGNORED,
                "A top UID's death ends its operations immediately");
        h.visible(false);
        set(h.process, "dead", false);
        h.ops.setMode(OP_WRITE_CLIPBOARD, UID, NAME, AppOpsManager.opToDefaultMode(OP_WRITE_CLIPBOARD));
        h.ops.finishOperation(peerSurvivor, OP_WAKE_LOCK, UID + 1, PEER, null);
        set(peerProcess, "dead", true);
        h.service.stopWatchingActive(active);
    }

    /** A recorder's muted states, as RecordingAppOp reports them to its native stream. */
    private static final class MuteLog implements RecordingAppOp.MuteSink {
        final List<String> events = new java.util.concurrent.CopyOnWriteArrayList<>();
        @Override public void muted(long cookie, boolean muted) { events.add(cookie + ":" + muted); }
    }
    private static RecordingAppOp recording(Harness h, IAppOpsService ops, long cookie, boolean permission,
            MuteLog sink) throws Exception {
        Constructor<RecordingAppOp> ctor = RecordingAppOp.class.getDeclaredConstructor(long.class, IAppOpsService.class,
                IBinder.class, int.class, String.class, java.util.function.BooleanSupplier.class, RecordingAppOp.MuteSink.class);
        ctor.setAccessible(true);
        return ctor.newInstance(cookie, ops, new Token(), UID, NAME, (java.util.function.BooleanSupplier)() -> permission, sink);
    }
    private static boolean begin(Harness h, RecordingAppOp op) throws Exception {
        boolean[] started = new boolean[1];
        h.asApp(() -> started[0] = (boolean)call(op, "begin", new Class<?>[0]));
        return started[0];
    }

    /**
     * Microphone: OP_RECORD_AUDIO for a recorder of the app's own process (RecordingAppOp), as
     * audioserver's startInput/stopInput and OpRecordAudioMonitor. The cookie sink is the native
     * stream's mute boundary; the AppOps service, its modes and UID states are the real ones.
     */
    private static void microphone() throws Exception {
        Harness h = new Harness();
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.RECORD_AUDIO, "default:0", 0);
        check(h.ops.checkOperationRaw(OP_RECORD_AUDIO, UID, NAME, null) == MODE_FOREGROUND,
                "RECORD_AUDIO without background audio is foreground-only");
        ActiveLog active = new ActiveLog();
        h.service.startWatchingActive(new int[]{OP_RECORD_AUDIO}, active);
        MuteLog sink = new MuteLog();

        // A cached UID: the start is a soft denial; the recorder runs silenced and the op is not active.
        RecordingAppOp recorder = recording(h, h.ops, 7, true, sink);
        check(begin(h, recorder) && sink.events.equals(List.of("7:true")) && !h.ops.isOperationActive(OP_RECORD_AUDIO, UID, NAME),
                "A background MODE_FOREGROUND recorder starts muted without an active op: " + sink.events);

        // Foreground: the watched mode change unmutes the recorder and starts its op.
        h.visible(true);
        check(h.ops.checkOperation(OP_RECORD_AUDIO, UID, NAME) == MODE_ALLOWED, "A top UID may record");
        drain(h); drain(h);
        check(sink.events.equals(List.of("7:true", "7:false")) && h.ops.isOperationActive(OP_RECORD_AUDIO, UID, NAME),
                "Coming to the foreground unmutes the recorder and makes the op active: " + sink.events);

        // MODE_IGNORED (compatibility revocation, AppOps' runtime setUidMode): muted, op paused.
        flags(h, Manifest.permission.RECORD_AUDIO, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT,
                PackageManager.FLAG_PERMISSION_REVOKED_COMPAT);
        drain(h); drain(h);
        check(h.ops.checkOperation(OP_RECORD_AUDIO, UID, NAME) == MODE_IGNORED
                && sink.events.equals(List.of("7:true", "7:false", "7:true")) && !h.ops.isOperationActive(OP_RECORD_AUDIO, UID, NAME),
                "MODE_IGNORED silences the live recorder and pauses its op: " + sink.events);
        flags(h, Manifest.permission.RECORD_AUDIO, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT, 0);
        drain(h); drain(h);
        check(sink.events.equals(List.of("7:true", "7:false", "7:true", "7:false")) && h.ops.isOperationActive(OP_RECORD_AUDIO, UID, NAME),
                "Allowing the op again unmutes the recorder and resumes its op: " + sink.events);

        // A second recorder nests on its own client; each finish ends only its own start.
        MuteLog other = new MuteLog();
        RecordingAppOp second = recording(h, h.ops, 8, true, other);
        check(begin(h, second) && other.events.equals(List.of("8:false")), "A foreground recorder starts unmuted");
        h.asApp(recorder::finish);
        check(h.ops.isOperationActive(OP_RECORD_AUDIO, UID, NAME), "Another recorder keeps the op active");
        h.asApp(second::finish);
        h.asApp(second::finish);
        check(!h.ops.isOperationActive(OP_RECORD_AUDIO, UID, NAME), "Finishing every recorder ends the op; a repeated finish is a no-op");
        flags(h, Manifest.permission.RECORD_AUDIO, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT,
                PackageManager.FLAG_PERMISSION_REVOKED_COMPAT);
        drain(h); drain(h);
        check(sink.events.size() == 4 && other.events.size() == 1, "Finished recorders no longer watch the op");
        flags(h, Manifest.permission.RECORD_AUDIO, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT, 0);
        drain(h);
        check(active.events.equals(List.of(UID + ":" + OP_RECORD_AUDIO + ":true", UID + ":" + OP_RECORD_AUDIO + ":false",
                UID + ":" + OP_RECORD_AUDIO + ":true", UID + ":" + OP_RECORD_AUDIO + ":false")),
                "Active-op observers see the recording start, pause, resume and end: " + active.events);

        // Hard denials: no RECORD_AUDIO, or MODE_ERRORED, deny the start; nothing stays watched or started.
        MuteLog denied = new MuteLog();
        check(!begin(h, recording(h, h.ops, 9, false, denied)) && denied.events.isEmpty()
                && !h.ops.isOperationActive(OP_RECORD_AUDIO, UID, NAME), "A recorder without RECORD_AUDIO does not start");
        // Gesher derives runtime ops from permissions, so MODE_ERRORED cannot be set for
        // OP_RECORD_AUDIO; this explicit boundary answers the start with it.
        List<String> calls = new ArrayList<>();
        IAppOpsService erroring = new IAppOpsService.Default() {
            @Override public void startWatchingModeWithFlags(int op, String name, int flags, IAppOpsCallback callback) { calls.add("watch"); }
            @Override public void stopWatchingMode(IAppOpsCallback callback) { calls.add("unwatch"); }
            @Override public SyncNotedAppOp startOperation(IBinder token, int op, int uid, String name, String tag, boolean startDefault,
                    boolean collect, String message, boolean collectMessage, int flags, int chain) {
                calls.add("start"); return new SyncNotedAppOp(MODE_ERRORED, op, tag, name);
            }
            @Override public void finishOperation(IBinder token, int op, int uid, String name, String tag) { calls.add("finish"); }
        };
        check(!begin(h, recording(h, erroring, 10, true, denied)) && denied.events.isEmpty()
                && calls.equals(List.of("watch", "start", "unwatch")), "MODE_ERRORED denies the start and releases its watch: " + calls);
        h.visible(false);
        h.service.stopWatchingActive(active);
    }

    /** A ready location service on the real AppOps service, with test providers only. */
    @SuppressWarnings("unchecked")
    private static LocationManagerService location(Harness h) throws Exception {
        LocationManagerService service = (LocationManagerService)UNSAFE.allocateInstance(LocationManagerService.class);
        set(service, "mPm", h.pm); set(service, "mAm", h.am); set(service, "mAppOps", h.ops);
        set(service, "mAppOpsToken", new Token()); set(service, "mWatchingAppOps", new java.util.concurrent.atomic.AtomicBoolean());
        set(service, "mLock", new Object()); set(service, "mModeLock", new Object());
        java.util.concurrent.ScheduledThreadPoolExecutor executor = new java.util.concurrent.ScheduledThreadPoolExecutor(1, r -> {
            Thread t = new Thread(r, "fixture-location"); t.setDaemon(true); return t;
        });
        set(service, "mExecutor", executor); set(service, "mExpirationExecutor", executor);
        set(service, "mRegistrations", new ArrayList<>()); set(service, "mLast", new java.util.HashMap<>());
        set(service, "mReportedEnabled", new java.util.HashMap<>());
        Class<?> provider = type("LocationManagerService$TestProvider");
        java.util.Map<String, Object> providers = new java.util.LinkedHashMap<>();
        for (String name : List.of("gps", "network")) {
            android.location.provider.ProviderProperties properties = new android.location.provider.ProviderProperties.Builder()
                    .setPowerUsage(name.equals("gps") ? android.location.provider.ProviderProperties.POWER_USAGE_HIGH
                            : android.location.provider.ProviderProperties.POWER_USAGE_LOW).build();
            Object test = make(provider, new Class<?>[]{String.class, android.location.provider.ProviderProperties.class}, name, properties);
            set(test, "enabled", true); providers.put(name, test);
        }
        set(service, "mTestProviders", providers);
        return service;
    }
    /**
     * Waits for a mode change to reach the location service. A permission-derived change
     * crosses AppOps' event thread twice (the publication, then each mode watcher's
     * callback, queued behind the first drain's marker), and the callback queues the
     * re-evaluation on the location executor; the last drain covers the active-op events
     * that re-evaluation dispatches.
     */
    private static void settle(Harness h, LocationManagerService service) throws Exception {
        drain(h); drain(h);
        ((java.util.concurrent.ScheduledThreadPoolExecutor)get(service, "mExecutor")).submit(() -> { }).get(5, TimeUnit.SECONDS);
        drain(h);
    }
    private static final class Fixes extends android.location.ILocationListener.Default {
        final Token token = new Token(); final List<android.location.Location> fixes = new java.util.concurrent.CopyOnWriteArrayList<>();
        @Override public IBinder asBinder() { return token; }
        @Override public void onLocationChanged(List<android.location.Location> locations, android.os.IRemoteCallback done) { fixes.addAll(locations); }
    }
    private static final class CurrentFix extends android.location.ILocationCallback.Default {
        final Token token = new Token(); final List<String> results = new java.util.concurrent.CopyOnWriteArrayList<>();
        @Override public IBinder asBinder() { return token; }
        @Override public void onLocation(android.location.Location location) { results.add(location == null ? "null" : location.getProvider()); }
    }
    private static void fix(LocationManagerService service, String provider) {
        android.location.Location fix = new android.location.Location(provider); fix.setLatitude(31.77); fix.setLongitude(35.21);
        fix.setAccuracy(5); fix.setTime(System.currentTimeMillis());
        fix.setElapsedRealtimeNanos(android.os.SystemClock.elapsedRealtimeNanos());
        service.setTestProviderLocation(provider, fix, "android", null);
    }

    /**
     * Location delivery (LocationProviderManager): permission plus OP_FINE_LOCATION's checkOp permit a
     * registration; an active one holds OP_MONITOR_LOCATION and, for a high-power provider,
     * OP_MONITOR_HIGH_POWER_LOCATION; deliveries and last locations note the op; mode and foreground
     * changes re-evaluate existing registrations.
     */
    private static void locationDelivery() throws Exception {
        Harness h = new Harness();
        for (String permission : List.of(Manifest.permission.ACCESS_FINE_LOCATION, Manifest.permission.ACCESS_COARSE_LOCATION)) {
            h.pm.permissions().grantRuntimePermission(NAME, permission, "default:0", 0);
        }
        check(h.ops.checkOperationRaw(OP_FINE_LOCATION, UID, NAME, null) == MODE_FOREGROUND,
                "Fine location without ACCESS_BACKGROUND_LOCATION is foreground-only");
        LocationManagerService service = location(h);
        ActiveLog active = new ActiveLog();
        h.service.startWatchingActive(new int[]{OP_MONITOR_LOCATION, OP_MONITOR_HIGH_POWER_LOCATION}, active);
        android.location.LocationRequest request = new android.location.LocationRequest.Builder(0).build();
        Fixes listener = new Fixes();

        // A cached UID: the registration exists but is not permitted, active or delivered to.
        h.asApp(() -> service.registerLocationListener("gps", request, listener, NAME, null, "fixture-listener"));
        fix(service, "gps");
        check(listener.fixes.isEmpty() && !h.ops.isOperationActive(OP_MONITOR_LOCATION, UID, NAME)
                && entry(h, UID, NAME, OP_FINE_LOCATION) == null,
                "A background registration without background location gets no updates and no monitor op");
        android.location.Location[] last = new android.location.Location[1];
        h.asApp(() -> last[0] = service.getLastLocation("gps", new android.location.LastLocationRequest.Builder().build(), NAME, null));
        AppOpsManager.OpEntry rejected = entry(h, UID, NAME, OP_FINE_LOCATION);
        check(last[0] == null && rejected != null && rejected.getLastRejectTime(OP_FLAG_SELF) > 0,
                "getLastLocation notes the op and withholds the location when it is denied");
        CurrentFix current = new CurrentFix();
        h.asApp(() -> service.getCurrentLocation("gps", new android.location.LocationRequest.Builder(0).setDurationMillis(30_000).build(),
                current, NAME, null, "fixture-current"));
        check(current.results.equals(List.of("null")), "An unpermitted getCurrentLocation fails at once with null: " + current.results);

        // Foreground: the existing registration is re-evaluated, becomes active and is delivered to.
        h.visible(true);
        check(h.ops.checkOperation(OP_FINE_LOCATION, UID, NAME) == MODE_ALLOWED, "A top UID may use location");
        settle(h, service);
        check(h.ops.isOperationActive(OP_MONITOR_LOCATION, UID, NAME) && h.ops.isOperationActive(OP_MONITOR_HIGH_POWER_LOCATION, UID, NAME),
                "A foreground registration on a high-power provider holds both monitor ops");
        long before = System.currentTimeMillis();
        fix(service, "gps");
        AppOpsManager.OpEntry noted = entry(h, UID, NAME, OP_FINE_LOCATION);
        check(listener.fixes.size() == 1 && noted.getLastAccessTime(OP_FLAG_SELF) >= before,
                "A permitted delivery notes OP_FINE_LOCATION and arrives");
        h.asApp(() -> last[0] = service.getLastLocation("gps", new android.location.LastLocationRequest.Builder().build(), NAME, null));
        check(last[0] != null, "A foreground getLastLocation returns the location");

        // Background without ACCESS_BACKGROUND_LOCATION: after Android's settle interval the
        // registration becomes inactive and its monitor ops end.
        h.visible(false);
        check(h.ops.checkOperation(OP_FINE_LOCATION, UID, NAME) == MODE_ALLOWED, "AOSP top-state settling preserves location briefly");
        Thread.sleep(5150);
        check(h.ops.checkOperation(OP_FINE_LOCATION, UID, NAME) == MODE_IGNORED, "The background UID's foreground-only op is ignored");
        settle(h, service);
        fix(service, "gps");
        check(listener.fixes.size() == 1 && !h.ops.isOperationActive(OP_MONITOR_LOCATION, UID, NAME)
                && !h.ops.isOperationActive(OP_MONITOR_HIGH_POWER_LOCATION, UID, NAME),
                "Going to the background stops deliveries and ends the monitor ops");

        // ACCESS_BACKGROUND_LOCATION makes the op allowed: the same registration resumes in the background.
        h.pm.permissions().grantRuntimePermission(NAME, Manifest.permission.ACCESS_BACKGROUND_LOCATION, "default:0", 0);
        check(h.ops.checkOperation(OP_FINE_LOCATION, UID, NAME) == MODE_ALLOWED, "Background location allows the op");
        settle(h, service);
        fix(service, "gps");
        check(listener.fixes.size() == 2 && h.ops.isOperationActive(OP_MONITOR_LOCATION, UID, NAME),
                "A mode change reaches the existing registration, which delivers in the background");

        // MODE_IGNORED through compatibility revocation (AppOps' runtime setUidMode) withholds it again.
        flags(h, Manifest.permission.ACCESS_FINE_LOCATION, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT,
                PackageManager.FLAG_PERMISSION_REVOKED_COMPAT);
        settle(h, service);
        fix(service, "gps");
        check(listener.fixes.size() == 2 && !h.ops.isOperationActive(OP_MONITOR_LOCATION, UID, NAME),
                "MODE_IGNORED makes the registration inactive");
        flags(h, Manifest.permission.ACCESS_FINE_LOCATION, PackageManager.FLAG_PERMISSION_REVOKED_COMPAT, 0);
        settle(h, service);
        check(h.ops.isOperationActive(OP_MONITOR_LOCATION, UID, NAME), "Allowing the op reactivates the registration");

        // Unregistering ends the monitor ops; observers saw each transition.
        h.asApp(() -> service.unregisterLocationListener(listener));
        check(!h.ops.isOperationActive(OP_MONITOR_LOCATION, UID, NAME) && !h.ops.isOperationActive(OP_MONITOR_HIGH_POWER_LOCATION, UID, NAME),
                "Unregistering finishes the registration's monitor ops");
        drain(h);
        String on = UID + ":" + OP_MONITOR_LOCATION + ":true", off = UID + ":" + OP_MONITOR_LOCATION + ":false";
        check(java.util.Collections.frequency(active.events, on) == 3 && java.util.Collections.frequency(active.events, off) == 3
                && active.events.contains(UID + ":" + OP_MONITOR_HIGH_POWER_LOCATION + ":true"),
                "Active observers see the monitor op start and end with each activation: " + active.events);
        h.service.stopWatchingActive(active);
        ((java.util.concurrent.ExecutorService)get(service, "mExecutor")).shutdownNow();
    }

    public static int run(boolean parcel) throws Exception {
        FixtureServiceContext.Scope previous = serviceContexts;
        try (FixtureServiceContext.Scope owned = new FixtureServiceContext.Scope()) {
            serviceContexts = owned;
            return runWithServiceContext(parcel);
        } finally { serviceContexts = previous; }
    }

    private static int runWithServiceContext(boolean parcel) throws Exception {
        binder = parcel; checks = 0;
        Harness h = new Harness(); fixedModeRefreshCost(h); modes(h); lifetimes(h); watchers(h); foreground(h); restrictions(h); delivery(h); persistence(h);
        protectedCameraAttribution(h);
        permissionCheckerEdges();
        foregroundServiceExit();
        asyncWatchers(h);
        watcherAdmission(new Harness());
        cameraRevocation();
        modeMatrix();
        proxyAttribution();
        uidProcessDeath();
        microphone();
        locationDelivery();
        return checks;
    }
    public static void main(String[] args) throws Exception {
        int total = run(true);
        System.out.println("AppOpsContractTest all passed: " + total + " checks; binder=true");
    }
}
