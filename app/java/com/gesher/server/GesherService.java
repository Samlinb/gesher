/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.app.WaitResult;
import android.content.Intent;

/**
 * {@code gesher}: what the launcher asks of the device that Android asks of other services
 * (PackageInstaller sessions, {@code adb shell}): install and uninstall a package, a
 * package's log, the exit code of its last process, the device's status, shutting down.
 * A plain Binder with its own transaction codes, called by {@link Client} (Parcels written
 * by hand: no AIDL interface of the framework fits).
 */
public final class GesherService extends Binder {
    public static final String NAME = "gesher";
    public static final String DESCRIPTOR = "com.gesher.IGesher";

    static final int INSTALL = IBinder.FIRST_CALL_TRANSACTION;
    static final int UNINSTALL = IBinder.FIRST_CALL_TRANSACTION + 1;
    static final int STATUS = IBinder.FIRST_CALL_TRANSACTION + 2;
    static final int SHUTDOWN = IBinder.FIRST_CALL_TRANSACTION + 3;
    static final int LAST_EXIT = IBinder.FIRST_CALL_TRANSACTION + 4;
    /** The window mode of a package's next process (WindowManagerService.setWindowMode). */
    static final int WINDOW_MODE = IBinder.FIRST_CALL_TRANSACTION + 5;
    /** A click on a toast, which Windows' toast activator gave a launcher (ADR 0051). */
    static final int TOAST_ACTIVATED = IBinder.FIRST_CALL_TRANSACTION + 6;
    /** The proxy of a package's next process (com.gesher.net.ProxySetting.setForLaunch). */
    static final int PROXY = IBinder.FIRST_CALL_TRANSACTION + 7;
    /** A host launch with an exact, retained process-generation exit receipt. */
    static final int START_ACTIVITY = IBinder.FIRST_CALL_TRANSACTION + 8;
    static final int START_SHORTCUT = IBinder.FIRST_CALL_TRANSACTION + 9;
    /** An installed app's special access switches (SpecialAccess): the Control Center's App info. */
    static final int SPECIAL_ACCESS = IBinder.FIRST_CALL_TRANSACTION + 10;
    /** The user turned a special access switch of an installed app on or off. */
    static final int SET_SPECIAL_ACCESS = IBinder.FIRST_CALL_TRANSACTION + 11;
    /** The Control Center closed the app details shown for these Settings requests. */
    static final int SETTINGS_CLOSED = IBinder.FIRST_CALL_TRANSACTION + 12;
    static final int SETTINGS_SHOWN = IBinder.FIRST_CALL_TRANSACTION + 13;
    static final int SETTINGS_VISIT_CLOSED = IBinder.FIRST_CALL_TRANSACTION + 14;
    static final int SET_SPECIAL_ACCESS_VISIT = IBinder.FIRST_CALL_TRANSACTION + 15;
    static final int INSTALL_CONFIRMED = IBinder.FIRST_CALL_TRANSACTION + 16;
    /** Saved accounts as "Base64(UTF-8 type) TAB Base64(UTF-8 name)" rows, and removing one on explicit user request. */
    static final int LIST_ACCOUNTS = IBinder.FIRST_CALL_TRANSACTION + 17;
    static final int REMOVE_ACCOUNT = IBinder.FIRST_CALL_TRANSACTION + 18;
    static final int DEVICE_ADMIN = IBinder.FIRST_CALL_TRANSACTION + 19;
    static final int APP_ISOLATION = IBinder.FIRST_CALL_TRANSACTION + 20;
    static final int PRIVATE_DATA = IBinder.FIRST_CALL_TRANSACTION + 21;
    static final int NETWORK_ACCESS = IBinder.FIRST_CALL_TRANSACTION + 22;
    static final int PUBLIC_SHELL = IBinder.FIRST_CALL_TRANSACTION + 23;

    static final String EXIT_DESCRIPTOR = "com.gesher.ILaunchExit";
    static final int EXIT_STATUS = IBinder.FIRST_CALL_TRANSACTION;
    public static final int EXIT_STARTING = 0;
    public static final int EXIT_RUNNING = 1;
    public static final int EXIT_FINISHED = 2;
    public static final int EXIT_UNAVAILABLE = 3;

    /** The resolved launch; the receipt belongs to its actual process generation. */
    public static final class LaunchResult {
        public final WaitResult result;
        public final int taskId;
        public final IBinder exitReceipt;

        public LaunchResult(WaitResult result, int taskId, IBinder exitReceipt) {
            this.result = java.util.Objects.requireNonNull(result);
            this.taskId = taskId;
            this.exitReceipt = exitReceipt;
        }
    }

    /** Unknown status is distinct from every possible 32-bit Windows exit code. */
    public static final class LaunchExit {
        public final int state;
        public final boolean hasExitCode;
        public final int exitCode;

        LaunchExit(int state, boolean hasExitCode, int exitCode) {
            if (state < EXIT_STARTING || state > EXIT_UNAVAILABLE
                    || hasExitCode != (state == EXIT_FINISHED)) {
                throw new IllegalStateException("Invalid launch exit receipt status");
            }
            this.state = state;
            this.hasExitCode = hasExitCode;
            this.exitCode = exitCode;
        }
    }

    /** What the service does; the system server implements it. */
    interface Device {
        default String privateData(String operation, String value) throws Exception {
            throw new UnsupportedOperationException("Private data maintenance unavailable");
        }
        default String networkAccess(String packageName, String operation) throws Exception {
            throw new UnsupportedOperationException("Network policy unavailable");
        }
        default String publicShell(String packageName) throws Exception {
            throw new UnsupportedOperationException("Public shell metadata is unavailable");
        }
        /** Host Settings may query/revoke, never silently activate an administrator. */
        default boolean deviceAdmin(String packageName, boolean revoke) {
            throw new UnsupportedOperationException("Device administrator controls unavailable");
        }
        String[] install(String apk) throws Exception;
        /** Explicit host installation may refresh installer eligibility without replacing code. */
        default String[] install(String apk, boolean explicitInstall) throws Exception {
            if (explicitInstall) throw new UnsupportedOperationException("Explicit host installation unavailable");
            return install(apk);
        }
        default String[] installConfirmed(String apk, String pkg, long version, String digest)
                throws Exception {
            throw new UnsupportedOperationException("Confirmed host installation unavailable");
        }
        default String appIsolation(String packageName, String operation) throws Exception {
            throw new UnsupportedOperationException("App isolation settings unavailable");
        }
        boolean uninstall(String packageName) throws Exception;
        String status();
        void shutdown(String reason);
        /** The exit code of the package's last process, or Integer.MIN_VALUE. */
        int lastExitCode(String packageName);
        /** Uses the normal activity-start checks and binds its resolved process generation. */
        default LaunchResult startActivityAndWait(Intent intent) throws Exception {
            throw new UnsupportedOperationException("Generation-bound host launch unavailable");
        }
        default LaunchResult startShortcutAndWait(String pkg, String key) throws Exception {
            throw new UnsupportedOperationException("Publisher-bound shortcut launch unavailable");
        }
        /** The app's special access switches: rows of "op-name TAB allowed|denied". */
        default String[] specialAccess(String packageName) {
            throw new UnsupportedOperationException("Special access unavailable");
        }
        /** Turns one switch on or off as the user chose; answers its row afterwards. */
        default String setSpecialAccess(String packageName, String opName, boolean allowed) {
            throw new UnsupportedOperationException("Special access unavailable");
        }
        /** Records a switch turn made while the corresponding Settings visits were visible. */
        default String setSpecialAccess(String packageName, String opName, boolean allowed,
                int panelPid, long panelStartedAt, String[] tokens) {
            return setSpecialAccess(packageName, opName, allowed);
        }
        /** The Control Center displayed these requests in this exact Windows process. */
        default int settingsScreensShown(int pid, long startedAt, String[] tokens) {
            throw new UnsupportedOperationException("Settings visits unavailable");
        }
        /** The Control Center closed these requests' details (SettingsResults tokens). */
        default int settingsScreensClosed(String[] tokens) {
            throw new UnsupportedOperationException("Settings results unavailable");
        }
        default int settingsScreensClosed(int pid, long startedAt, String[] tokens) {
            return settingsScreensClosed(tokens);
        }
        /** Saved accounts on the device, each as Base64 UTF-8 type TAB Base64 UTF-8 name. */
        default String[] listAccounts() {
            throw new UnsupportedOperationException("Account management unavailable");
        }
        /** Removes a saved account on explicit host request; returns whether it existed. */
        default boolean removeAccount(String type, String name) {
            throw new UnsupportedOperationException("Account management unavailable");
        }
        /** A call came: the device is not idle. */
        void touch();
        /** A click on a toast of {@code appId} with the toast's {@code arguments}. */
        void toastActivated(String appId, String arguments);
    }

    private final Device mDevice;
    private final CallerIdentity mCallers;

    GesherService(Device device) {
        super(DESCRIPTOR);
        mDevice = device;
        Services.Created created = Services.sLast;
        mCallers = created == null ? null : new CallerIdentity(created.pm, created.atm);
    }

    @Override
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
            throws RemoteException {
        if (code < INSTALL || code > PUBLIC_SHELL) {
            return super.onTransact(code, data, reply, flags);
        }
        data.enforceInterface(DESCRIPTOR);
        if (mCallers == null ? Binder.getCallingPid() != android.os.Process.myPid()
                : !mCallers.isSystem()) {
            throw new SecurityException("The Gesher control service is restricted to the host shell");
        }
        mDevice.touch();
        try {
            switch (code) {
                case PRIVATE_DATA: {
                    String operation = data.readString(), value = data.readString();
                    data.enforceNoDataAvail();
                    String result = mDevice.privateData(operation, value);
                    reply.writeNoException(); reply.writeString(result); return true;
                }
                case PUBLIC_SHELL: {
                    String packageName = data.readString();
                    data.enforceNoDataAvail();
                    String result = mDevice.publicShell(packageName);
                    reply.writeNoException(); reply.writeString(result); return true;
                }
                case NETWORK_ACCESS: {
                    String packageName = data.readString(), operation = data.readString();
                    data.enforceNoDataAvail();
                    String result = mDevice.networkAccess(packageName, operation);
                    reply.writeNoException(); reply.writeString(result); return true;
                }
                case INSTALL: {
                    String apk = data.readString();
                    // Older launchers send only the path. Absence must preserve the
                    // ordinary launch behavior, never infer an explicit reinstall.
                    boolean extended = data.dataAvail() != 0;
                    boolean explicitInstall = false;
                    if (extended) {
                        if (data.dataAvail() != Integer.BYTES) {
                            throw new IllegalArgumentException("Invalid host install intent payload");
                        }
                        int intent = data.readInt();
                        if (intent != 0 && intent != 1) {
                            throw new IllegalArgumentException("Invalid host install intent");
                        }
                        explicitInstall = intent == 1;
                    }
                    data.enforceNoDataAvail();
                    String[] result = mDevice.install(apk, explicitInstall);
                    reply.writeNoException();
                    reply.writeStringArray(result);
                    // An updated launcher must not mistake an older server ignoring
                    // the extension for a completed explicit reinstall.
                    if (extended) reply.writeInt(explicitInstall ? 1 : 0);
                    return true;
                }
                case INSTALL_CONFIRMED: {
                    String apk = data.readString();
                    String pkg = data.readString();
                    long version = data.readLong();
                    String digest = data.readString();
                    data.enforceNoDataAvail();
                    String[] result = mDevice.installConfirmed(apk, pkg, version, digest);
                    reply.writeNoException();
                    reply.writeStringArray(result);
                    return true;
                }
                case APP_ISOLATION: {
                    String pkg = data.readString();
                    String operation = data.readString();
                    data.enforceNoDataAvail();
                    String result = mDevice.appIsolation(pkg, operation);
                    reply.writeNoException();
                    reply.writeString(result);
                    return true;
                }
                case UNINSTALL: {
                    boolean removed = mDevice.uninstall(data.readString());
                    reply.writeNoException();
                    reply.writeBoolean(removed);
                    return true;
                }
                case STATUS:
                    reply.writeNoException();
                    reply.writeString(mDevice.status());
                    return true;
                case SHUTDOWN:
                    mDevice.shutdown(data.readString());
                    reply.writeNoException();
                    return true;
                case LAST_EXIT:
                    int exit = mDevice.lastExitCode(data.readString());
                    reply.writeNoException();
                    reply.writeInt(exit);
                    return true;
                case WINDOW_MODE: {
                    String pkg = data.readString();
                    WindowManagerService.setWindowMode(pkg, data.readString());
                    reply.writeNoException();
                    return true;
                }
                case TOAST_ACTIVATED: {
                    String appId = data.readString();
                    mDevice.toastActivated(appId, data.readString());
                    reply.writeNoException();
                    return true;
                }
                case PROXY: {
                    String pkg = data.readString();
                    com.gesher.net.ProxySetting.setForLaunch(pkg, data.readString());
                    reply.writeNoException();
                    return true;
                }
                case START_ACTIVITY: {
                    Intent intent = data.readTypedObject(Intent.CREATOR);
                    data.enforceNoDataAvail();
                    if (intent == null) throw new IllegalArgumentException("Missing launch intent");
                    LaunchResult result = mDevice.startActivityAndWait(intent);
                    reply.writeNoException();
                    reply.writeTypedObject(result.result, 0);
                    reply.writeInt(result.taskId);
                    reply.writeStrongBinder(result.exitReceipt);
                    return true;
                }
                case START_SHORTCUT: {
                    String pkg = data.readString(), key = data.readString();
                    data.enforceNoDataAvail();
                    LaunchResult result = mDevice.startShortcutAndWait(pkg, key);
                    reply.writeNoException(); reply.writeTypedObject(result.result, 0);
                    reply.writeInt(result.taskId); reply.writeStrongBinder(result.exitReceipt);
                    return true;
                }
                case DEVICE_ADMIN: {
                    String pkg = data.readString();
                    boolean revoke = data.readBoolean();
                    data.enforceNoDataAvail();
                    boolean active = mDevice.deviceAdmin(pkg, revoke);
                    reply.writeNoException();
                    reply.writeBoolean(active);
                    return true;
                }
                case SPECIAL_ACCESS: {
                    String pkg = data.readString();
                    data.enforceNoDataAvail();
                    String[] rows = mDevice.specialAccess(pkg);
                    reply.writeNoException();
                    reply.writeStringArray(rows);
                    return true;
                }
                case SET_SPECIAL_ACCESS:
                case SET_SPECIAL_ACCESS_VISIT: {
                    String pkg = data.readString(), op = data.readString();
                    boolean allowed = data.readBoolean();
                    String row;
                    if (code == SET_SPECIAL_ACCESS) {
                        data.enforceNoDataAvail();
                        row = mDevice.setSpecialAccess(pkg, op, allowed);
                    } else {
                        int pid = data.readInt();
                        long startedAt = data.readLong();
                        String[] tokens = readSettingsTokens(data);
                        row = mDevice.setSpecialAccess(pkg, op, allowed, pid, startedAt, tokens);
                    }
                    reply.writeNoException();
                    reply.writeString(row);
                    return true;
                }
                case SETTINGS_CLOSED: {
                    String[] tokens = readSettingsTokens(data);
                    int answered = mDevice.settingsScreensClosed(tokens);
                    reply.writeNoException();
                    reply.writeInt(answered);
                    return true;
                }
                case SETTINGS_SHOWN:
                case SETTINGS_VISIT_CLOSED: {
                    int pid = data.readInt();
                    long startedAt = data.readLong();
                    String[] tokens = readSettingsTokens(data);
                    int count = code == SETTINGS_SHOWN ? mDevice.settingsScreensShown(pid, startedAt, tokens)
                            : mDevice.settingsScreensClosed(pid, startedAt, tokens);
                    reply.writeNoException();
                    reply.writeInt(count);
                    return true;
                }
                case LIST_ACCOUNTS: {
                    data.enforceNoDataAvail();
                    String[] rows = mDevice.listAccounts();
                    reply.writeNoException();
                    reply.writeStringArray(rows);
                    return true;
                }
                case REMOVE_ACCOUNT: {
                    String type = data.readString(), name = data.readString();
                    data.enforceNoDataAvail();
                    boolean removed = mDevice.removeAccount(type, name);
                    reply.writeNoException();
                    reply.writeBoolean(removed);
                    return true;
                }
                default:
                    return false;
            }
        } catch (Exception e) {
            SystemServer.log("gesher service: transaction " + code + " failed: " + e);
            reply.setDataPosition(0);
            reply.writeException(e instanceof RuntimeException ? e
                    : new IllegalStateException(e.toString(), e));
            return true;
        }
    }

    private static String[] readSettingsTokens(Parcel data) {
        String[] tokens = data.createStringArray();
        data.enforceNoDataAvail();
        if (tokens == null || tokens.length > SettingsResults.MAX_PENDING) {
            throw new IllegalArgumentException("Invalid settings visit tokens");
        }
        for (String token : tokens) {
            if (!SettingsResults.validToken(token)) {
                throw new IllegalArgumentException("Invalid settings visit token");
            }
        }
        return tokens;
    }

    /** The launcher's side. */
    public static final class Client {
        private final IBinder mBinder;

        private Client(IBinder binder) {
            mBinder = binder;
        }

        /** The device's service, or null if it is not registered. */
        public static Client find() {
            IBinder b = ServiceManager.checkService(NAME);
            return b == null ? null : new Client(b);
        }

        public String privateData(String operation, String value) throws RemoteException {
            return twoStrings(PRIVATE_DATA, operation, value);
        }
        public String networkAccess(String packageName, String operation) throws RemoteException {
            return twoStrings(NETWORK_ACCESS, packageName, operation);
        }
        public String publicShell(String packageName) throws RemoteException {
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR); data.writeString(packageName);
                if (!mBinder.transact(PUBLIC_SHELL, data, reply, 0)) throw new RemoteException("Public shell metadata failed");
                reply.readException(); String result = reply.readString(); reply.enforceNoDataAvail(); return result;
            } finally { data.recycle(); reply.recycle(); }
        }
        private String twoStrings(int code, String first, String second) throws RemoteException {
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR); data.writeString(first); data.writeString(second);
                if (!mBinder.transact(code, data, reply, 0)) throw new RemoteException("Private service operation unavailable");
                reply.readException(); String result = reply.readString(); reply.enforceNoDataAvail(); return result;
            } finally { data.recycle(); reply.recycle(); }
        }

        private Parcel call(int code, String arg) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                if (arg != null) data.writeString(arg);
                mBinder.transact(code, data, reply, 0);
                reply.readException();
                return reply;
            } catch (RuntimeException | RemoteException e) {
                reply.recycle();
                throw e;
            } finally {
                data.recycle();
            }
        }

        /** Installs or updates: package, what was done, code path, version code. */
        public String[] install(String apk) throws RemoteException {
            Parcel reply = call(INSTALL, apk);
            try {
                return reply.createStringArray();
            } finally {
                reply.recycle();
            }
        }

        /** Only an explicit host install asks to refresh unchanged-package eligibility. */
        public String[] install(String apk, boolean explicitInstall) throws RemoteException {
            if (!explicitInstall) return install(apk);
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeString(apk);
                data.writeInt(1);
                if (!mBinder.transact(INSTALL, data, reply, 0)) {
                    throw new RemoteException("Host installation unavailable");
                }
                reply.readException();
                String[] result = reply.createStringArray();
                if (reply.dataAvail() != Integer.BYTES || reply.readInt() != 1) {
                    throw new IllegalStateException(
                            "Explicit host installation unavailable; restart the Gesher device after updating");
                }
                return result;
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        public String[] installConfirmed(String apk, String pkg, long version, String digest)
                throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeString(apk);
                data.writeString(pkg);
                data.writeLong(version);
                data.writeString(digest);
                if (!mBinder.transact(INSTALL_CONFIRMED, data, reply, 0)) {
                    throw new IllegalStateException(
                            "Confirmed host installation unavailable; restart the Gesher device after updating");
                }
                reply.readException();
                return reply.createStringArray();
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        public boolean uninstall(String packageName) throws RemoteException {
            Parcel reply = call(UNINSTALL, packageName);
            try {
                return reply.readBoolean();
            } finally {
                reply.recycle();
            }
        }

        public String appIsolation(String packageName, String operation) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeString(packageName);
                data.writeString(operation);
                if (!mBinder.transact(APP_ISOLATION, data, reply, 0)) {
                    throw new UnsupportedOperationException("App isolation settings unavailable");
                }
                reply.readException();
                return reply.readString();
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        public String status() throws RemoteException {
            Parcel reply = call(STATUS, null);
            try {
                return reply.readString();
            } finally {
                reply.recycle();
            }
        }

        public void shutdown(String reason) throws RemoteException {
            call(SHUTDOWN, reason).recycle();
        }

        /**
         * The window mode ({@code window}, {@code hidden}, {@code headless}) of the
         * package's processes the system server starts from now on.
         */
        public void setWindowMode(String packageName, String mode) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeString(packageName);
                data.writeString(mode);
                mBinder.transact(WINDOW_MODE, data, reply, 0);
                reply.readException();
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        /**
         * The proxy ({@code host:port}, {@code direct}, {@code windows}; null: the saved
         * settings) of the package's processes the system server starts from now on.
         */
        public void setProxy(String packageName, String value) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeString(packageName);
                data.writeString(value);
                mBinder.transact(PROXY, data, reply, 0);
                reply.readException();
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        /** Hands the device a toast click that Windows gave this process (the activator). */
        public void toastActivated(String appId, String arguments) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeString(appId);
                data.writeString(arguments);
                mBinder.transact(TOAST_ACTIVATED, data, reply, 0);
                reply.readException();
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        /** A device whose system server predates a transaction answers it with nothing. */
        private static UnsupportedOperationException olderDevice() {
            return new UnsupportedOperationException("The running Gesher device does not support"
                    + " this; restart it (gesher-app shutdown) to use the installed version");
        }

        /** Queries current enrollment, optionally revoking it; never grants administration. */
        public boolean deviceAdmin(String packageName, boolean revoke) throws RemoteException {
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeString(java.util.Objects.requireNonNull(packageName));
                data.writeBoolean(revoke);
                if (!mBinder.transact(DEVICE_ADMIN, data, reply, 0)) throw olderDevice();
                reply.readException();
                return reply.readBoolean();
            } finally { data.recycle(); reply.recycle(); }
        }

        /** The installed app's special access switches: rows of "op-name TAB allowed|denied". */
        public String[] specialAccess(String packageName) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeString(java.util.Objects.requireNonNull(packageName));
                if (!mBinder.transact(SPECIAL_ACCESS, data, reply, 0)) throw olderDevice();
                reply.readException();
                String[] rows = reply.createStringArray();
                if (rows == null) throw olderDevice();
                return rows;
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        public int reportSettingsVisit(boolean shown, int pid, long startedAt, String[] tokens)
                throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeInt(pid);
                data.writeLong(startedAt);
                data.writeStringArray(tokens);
                int code = shown ? SETTINGS_SHOWN : SETTINGS_VISIT_CLOSED;
                if (!mBinder.transact(code, data, reply, 0)) throw olderDevice();
                reply.readException();
                return reply.readInt();
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        /** Reports the requests whose app details the Control Center closed. */
        public int settingsScreensClosed(String[] tokens) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeStringArray(java.util.Objects.requireNonNull(tokens));
                if (!mBinder.transact(SETTINGS_CLOSED, data, reply, 0)) throw olderDevice();
                reply.readException();
                return reply.readInt();
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        /** Turns one special access switch on or off, as the user chose; answers its row. */
        public String setSpecialAccess(String packageName, String opName, boolean allowed)
                throws RemoteException {
            return setSpecialAccess(packageName, opName, allowed, 0, 0, new String[0]);
        }

        public String setSpecialAccess(String packageName, String opName, boolean allowed,
                int pid, long startedAt, String[] tokens) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeString(packageName);
                data.writeString(opName);
                data.writeBoolean(allowed);
                if (tokens.length > 0) {
                    data.writeInt(pid);
                    data.writeLong(startedAt);
                    data.writeStringArray(tokens);
                }
                int code = tokens.length == 0 ? SET_SPECIAL_ACCESS : SET_SPECIAL_ACCESS_VISIT;
                if (!mBinder.transact(code, data, reply, 0)) throw olderDevice();
                reply.readException();
                String row = reply.readString();
                if (row == null) throw olderDevice();
                return row;
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        public int lastExitCode(String packageName) throws RemoteException {
            Parcel reply = call(LAST_EXIT, packageName);
            try {
                return reply.readInt();
            } finally {
                reply.recycle();
            }
        }

        /** Starts through the host control service without a package-wide exit lookup. */
        public LaunchResult startActivityAndWait(Intent intent) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeTypedObject(java.util.Objects.requireNonNull(intent), 0);
                if (!mBinder.transact(START_ACTIVITY, data, reply, 0)) {
                    throw new RemoteException("Gesher device does not support generation-bound launches");
                }
                reply.readException();
                WaitResult result = reply.readTypedObject(WaitResult.CREATOR);
                int taskId = reply.readInt();
                IBinder receipt = reply.readStrongBinder();
                reply.enforceNoDataAvail();
                return new LaunchResult(result, taskId, receipt);
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        /** The server re-resolves the stored shortcut and pins its actual publisher. */
        public LaunchResult startShortcutAndWait(String pkg, String key) throws RemoteException {
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR); data.writeString(pkg); data.writeString(key);
                if (!mBinder.transact(START_SHORTCUT, data, reply, 0)) throw new RemoteException("Publisher-bound shortcut launch unavailable");
                reply.readException();
                WaitResult result = reply.readTypedObject(WaitResult.CREATOR);
                int taskId = reply.readInt(); IBinder receipt = reply.readStrongBinder();
                reply.enforceNoDataAvail(); return new LaunchResult(result, taskId, receipt);
            } finally { data.recycle(); reply.recycle(); }
        }

        /** Reads only the status of the process generation captured by a host launch. */
        public LaunchExit launchExit(IBinder receipt) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(EXIT_DESCRIPTOR);
                if (!java.util.Objects.requireNonNull(receipt).transact(EXIT_STATUS, data, reply, 0)) {
                    throw new RemoteException("Launch exit receipt is unavailable");
                }
                reply.readException();
                LaunchExit result = new LaunchExit(reply.readInt(), reply.readBoolean(), reply.readInt());
                reply.enforceNoDataAvail();
                return result;
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        /** Saved accounts on the device, each formatted as Base64 UTF-8 type TAB Base64 UTF-8 name. */
        public String[] listAccounts() throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                if (!mBinder.transact(LIST_ACCOUNTS, data, reply, 0)) throw olderDevice();
                reply.readException();
                String[] rows = reply.createStringArray();
                if (rows == null) throw olderDevice();
                return rows;
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        /** Removes a saved account on explicit host request; returns whether it existed. */
        public boolean removeAccount(String type, String name) throws RemoteException {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeString(java.util.Objects.requireNonNull(type));
                data.writeString(java.util.Objects.requireNonNull(name));
                if (!mBinder.transact(REMOVE_ACCOUNT, data, reply, 0)) throw olderDevice();
                reply.readException();
                return reply.readBoolean();
            } finally {
                data.recycle();
                reply.recycle();
            }
        }
    }
}
