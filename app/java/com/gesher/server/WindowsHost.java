/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * What the device-state services ask of Windows (devsvc track, docs/services.md "Device
 * services", ADR 0038): the clipboard, a timer for alarms that follows the wall clock and
 * Windows' sleep, power status and requests, the network list manager, the time zone,
 * toasts, and the events of a hidden window (clipboard changes, clock and time zone
 * changes, sleep and resume, power status, toast clicks), which a Java thread hands to
 * {@link Listener}s. The natives are {@code compat/devsvc} (libandroid_runtime's builtin
 * library); without them ({@link #available} false: a runtime built before them) the
 * services fall back to keeping their state in the system server only.
 */
public final class WindowsHost {
    private WindowsHost() {
    }

    /** Probe this backend's version without submitting a lock request. */
    static boolean deviceAdminAvailable() {
        if (!available()) return false;
        try { return nativeDeviceAdminAvailable(); }
        catch (LinkageError missing) { return false; }
    }
    private static native boolean nativeDeviceAdminAvailable();

    public static final int EVENT_CLIPBOARD = 1;
    public static final int EVENT_TIME_CHANGED = 1 << 1;
    public static final int EVENT_RESUMED = 1 << 2;
    public static final int EVENT_POWER_STATUS = 1 << 3;
    public static final int EVENT_SUSPENDING = 1 << 4;
    public static final int EVENT_SETTING_CHANGED = 1 << 5;
    public static final int EVENT_TOAST_ACTIVATED = 1 << 6;
    public static final int EVENT_DISPLAY_STATE = 1 << 7;
    public static final int DISPLAY_STATE_UNKNOWN = -1;
    public static final int DISPLAY_STATE_OFF = 0;
    public static final int DISPLAY_STATE_ON = 1;
    public static final int DISPLAY_STATE_DIMMED = 2;

    /** AlarmWait's answers. */
    static final int ALARM_TIME = 0;
    static final int ALARM_KICKED = 1;
    static final int ALARM_TIMEOUT = 2;

    /** Gets the events of the hidden window, on the "windows-events" thread. */
    public interface Listener {
        void onWindowsEvents(int events);
    }

    private static final List<Listener> sListeners = new CopyOnWriteArrayList<>();
    private static final Object sFallbackAlarm = new Object();
    private static volatile Boolean sAvailable;
    private static boolean sStarted;  // guarded by WindowsHost.class
    private static boolean sKicked;   // guarded by sFallbackAlarm

    /** Whether the natives are there (the runtime has compat/devsvc). */
    public static boolean available() {
        Boolean a = sAvailable;
        if (a == null) {
            try {
                nativeClipboardSequence();
                a = true;
            } catch (UnsatisfiedLinkError e) {
                a = false;
                SystemServer.log("devsvc: no Windows natives in this runtime (" + e.getMessage()
                        + "): device services keep their state in the system server only");
            }
            sAvailable = a;
        }
        return a;
    }

    /** Adds a listener, starting the event window and its thread on the first. */
    public static void addListener(Listener listener) {
        sListeners.add(listener);
        if (!available()) return;
        synchronized (WindowsHost.class) {
            if (sStarted) return;
            sStarted = true;
        }
        long window = nativeStartEvents();
        // The handle is in the log for the tests: they send the window WM_TIMECHANGE by
        // handle, since FindWindow from another window station or desktop (CI) misses it.
        SystemServer.log("devsvc: Windows events " + (window != 0
                ? "from a hidden window 0x" + Long.toHexString(window)
                : "not available (no window)"));
        Thread t = new Thread(() -> {
            boolean retryDesktopSettings = false;
            while (true) {
                // This server-owned dispatcher has no housekeeping deadline.
                // The native condition variable wakes on actual window/activation events.
                int events = nativeWaitEvents(retryDesktopSettings ? 1000 : -1);
                if (retryDesktopSettings) events |= EVENT_SETTING_CHANGED;
                if (events == 0) continue;
                if ((events & EVENT_SETTING_CHANGED) != 0 && DesktopFiles.enabled() && inSystemServer()) {
                    int refreshed = DesktopFiles.refreshDesktopSnapshot();
                    retryDesktopSettings = refreshed != 0;
                    if (retryDesktopSettings) {
                        SystemServer.log("devsvc: desktop settings publication failed: " + refreshed);
                        events &= ~EVENT_SETTING_CHANGED;
                    }
                }
                for (Listener l : sListeners) {
                    try {
                        l.onWindowsEvents(events);
                    } catch (Throwable e) {
                        SystemServer.log("devsvc: a Windows event listener failed: " + e);
                    }
                }
            }
        }, "windows-events");
        t.setDaemon(true);
        t.start();
    }

    /** Releases a service's event subscription; the shared event thread belongs to the server. */
    public static void removeListener(Listener listener) {
        sListeners.remove(listener);
    }

    /**
     * Whether this process is a system server (SystemServer sets GESHER_BINDER_UID to the
     * system uid before it creates the services), not an app's own (--single-process).
     */
    static boolean inSystemServer() {
        return String.valueOf(android.os.Process.SYSTEM_UID).equals(
                System.getenv("GESHER_BINDER_UID"));
    }

    /** The oldest toast click not yet taken: app id, tag, group, arguments; or null. */
    public static String[] nextActivation() {
        return available() ? nativeNextActivation() : null;
    }

    // --- clipboard ----------------------------------------------------------------------

    /** Native foreground PID and creation FILETIME, or null when no stable owner is known. */
    public static long[] foregroundProcess() {
        if (!available()) return null;
        try { return nativeForegroundProcess(); }
        catch (UnsatisfiedLinkError unavailable) { return null; }
    }

    /** Windows session lock state: 0 unlocked, 1 locked, -1 unknown. */
    public static int sessionLockState() {
        if (!available()) return -1;
        try { return nativeSessionLockState(); }
        catch (UnsatisfiedLinkError unavailable) { return -1; }
    }

    /** Locks this real Windows session and waits for an observed locked state. */
    public static boolean lockWorkstation() {
        if (!available()) return false;
        try { return nativeLockWorkstation(); }
        catch (UnsatisfiedLinkError unavailable) { return false; }
    }

    public static String clipboardText() {
        return available() ? nativeClipboardText() : null;
    }

    public static String clipboardHtml() {
        return available() ? nativeClipboardHtml() : null;
    }

    public static byte[] clipboardImage() {
        if (!available()) return null;
        try {
            return nativeClipboardImage();
        } catch (Throwable t) {
            return null;
        }
    }

    public static boolean hasClipboardImage() {
        if (!available()) return false;
        try {
            return nativeHasClipboardImage();
        } catch (Throwable t) {
            return false;
        }
    }

    public static boolean setClipboard(String text, String html) {
        if (!available()) return false;
        try {
            return nativeSetClipboard(text, html);
        } catch (Throwable t) {
            return false;
        }
    }

    public static boolean setClipboardRich(String text, String html, byte[] imageBytes) {
        if (!available()) return false;
        try {
            return nativeSetClipboardRich(text, html, imageBytes);
        } catch (Throwable t) {
            return false;
        }
    }

    /** Exact private publication and complete native buffers bind this one write's sequence.
     * Zero means unavailable or raced completion; a later sequence always invalidates the receipt. */
    static int setClipboardSequence(String text, String html, byte[] image) {
        if (!available()) return 0;
        try {
            return image == null ? nativeSetClipboardSequence(text, html)
                    : nativeSetClipboardRichSequence(text, html, image);
        } catch (UnsatisfiedLinkError unavailable) { return 0; }
    }

    static int clearClipboardSequence() {
        if (!available()) return 0;
        try { return nativeClearClipboardSequence(); }
        catch (UnsatisfiedLinkError unavailable) { return 0; }
    }

    static boolean retainClipboardPublisher() {
        if (!available()) return false;
        try { return nativeRetainClipboardPublisher(); }
        catch (UnsatisfiedLinkError unavailable) { return false; }
    }

    static void releaseClipboardPublisher() {
        nativeReleaseClipboardPublisher();
    }

    public static int clipboardSequence() {
        return available() ? nativeClipboardSequence() : 0;
    }

    // --- alarms -------------------------------------------------------------------------

    /**
     * Waits until the wall clock reaches {@code utcMillis} (a Windows waitable timer: it
     * follows clock changes and fires on resume when the time passed during sleep; with
     * {@code wakeup}, it may wake Windows), {@link #alarmKick}, or {@code timeoutMs}.
     */
    static int alarmWait(long utcMillis, boolean wakeup, int timeoutMs) {
        if (available()) return nativeAlarmWait(utcMillis, wakeup, timeoutMs);
        long wait = Math.max(0, Math.min(timeoutMs, utcMillis - System.currentTimeMillis()));
        synchronized (sFallbackAlarm) {
            if (!sKicked && wait > 0) {
                try {
                    sFallbackAlarm.wait(wait);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
            }
            boolean kicked = sKicked;
            sKicked = false;
            if (kicked) return ALARM_KICKED;
        }
        return System.currentTimeMillis() >= utcMillis ? ALARM_TIME : ALARM_TIMEOUT;
    }

    static void alarmKick() {
        if (available()) {
            nativeAlarmKick();
            return;
        }
        synchronized (sFallbackAlarm) {
            sKicked = true;
            sFallbackAlarm.notifyAll();
        }
    }

    // --- power ----------------------------------------------------------------------------

    /**
     * GetSystemPowerStatus: {AC line (0 off, 1 on, 255 unknown), battery flag (8 charging,
     * 128 no battery, 255 unknown), percent (255 unknown), 1 if battery saver is on}; null
     * if unknown.
     */
    public static int[] powerStatus() {
        return available() ? nativePowerStatus() : null;
    }

    /** A power request of the process (powercfg /requests shows {@code reason}). */
    public static boolean keepAwake(String reason, boolean system, boolean display) {
        return available() && nativeKeepAwake(reason, system, display);
    }

    /** Milliseconds since the user's last input; 0 if unknown. */
    public static long idleMillis() {
        return available() ? nativeIdleMillis() : 0;
    }

    /** Last observed Windows session display state; UNKNOWN until actually reported. */
    public static int sessionDisplayState() {
        if (!available()) return DISPLAY_STATE_UNKNOWN;
        try { return nativeSessionDisplayState(); }
        catch (UnsatisfiedLinkError unavailable) { return DISPLAY_STATE_UNKNOWN; }
    }

    /** Observed continuous display-off time without input; 0 if active or unknown. */
    public static long jobIdleMillis() {
        if (!available()) return 0;
        try { return nativeJobIdleMillis(); }
        catch (UnsatisfiedLinkError unavailable) { return 0; }
    }

    /**
     * Display-off time without input as {@link #jobIdleMillis()} reads it, or
     * {@link DeviceConstraints#NOT_OFF} unless Windows reported the session display OFF. Unlike
     * jobIdleMillis, a display that has just gone off (0) is told apart from one that is on.
     */
    public static long jobIdleReading() {
        if (sessionDisplayState() != DISPLAY_STATE_OFF) return DeviceConstraints.NOT_OFF;
        return jobIdleMillis();
    }

    /**
     * The hardware behind system features (compat/devsvc/devsvc_hardware.cc,
     * docs/system-features.md): {touch digitizer contacts (0 without a touch digitizer),
     * audio render endpoints active or unplugged, wired Ethernet interfaces}, -1 for a count Windows
     * could not give; null without the natives.
     */
    public static int[] hardwareSummary() {
        if (!available()) return null;
        try { return nativeHardwareSummary(); }
        catch (UnsatisfiedLinkError unavailable) { return null; }
    }

    /**
     * The OpenGL ES version the default EGL display gives (compat/bionic/egl_gles.cc,
     * docs/system-features.md): 0x30000 on a hardware Direct3D 11 device with ES 3.0,
     * 0x20000 on WARP or a GPU without ES 3.0, 0 without ANGLE or a Direct3D device;
     * -1 without the natives.
     */
    public static int glEsVersion() {
        if (!available()) return -1;
        try { return nativeGlEsVersion(); }
        catch (UnsatisfiedLinkError unavailable) { return -1; }
    }

    /** Bits: 1 connected, 2 internet, 4 metered; -1 if unknown. */
    public static int networkState() {
        return available() ? nativeNetworkState() : -1;
    }

    /** The Windows time zone's key name, or null. */
    public static String timeZoneKeyName() {
        return available() ? nativeTimeZoneKeyName() : null;
    }

    /**
     * Windows' computer name as Settings > System > About shows it (the physical DNS host
     * name, case kept), or null: Settings.Global.DEVICE_NAME (docs/device-identity.md).
     */
    public static String computerName() {
        if (!available()) return null;
        try { return nativeComputerName(); }
        catch (UnsatisfiedLinkError unavailable) { return null; }
    }

    // --- toasts ---------------------------------------------------------------------------

    /** Optional visual preference. The Windows notification center remains authoritative. */
    public static boolean androidHeadsUpEnabled() {
        if (!available()) return false;
        try { return nativeAndroidHeadsUpEnabled(); }
        catch (UnsatisfiedLinkError unavailable) { return false; }
    }

    public static int showAndroidHeadsUp(String appId, String tag, String group,
            String appLabel, String title, String text, String iconPath,
            String launchArguments, String[] labels, String[] arguments, boolean high,
            boolean updateOnly) {
        if (!available()) return 0x80004001;
        try {
            return nativeShowAndroidHeadsUp(appId, tag, group, appLabel, title, text, iconPath,
                    launchArguments, labels, arguments, high, updateOnly);
        } catch (UnsatisfiedLinkError unavailable) {
            return 0x80004001;  // Tell the caller to use the ordinary Windows banner.
        }
    }

    public static void dismissAndroidHeadsUp(String appId, String tag, String group) {
        if (!available()) return;
        try { nativeDismissAndroidHeadsUp(appId, tag, group); }
        catch (UnsatisfiedLinkError unavailable) { /* No optional renderer to dismiss. */ }
    }

    /** Shows a toast; returns its HRESULT (0: shown). */
    public static int showToast(String appId, String tag, String group, String xml,
            boolean suppressPopup, boolean high) {
        return available() ? nativeShowToast(appId, tag, group, xml, suppressPopup, high)
                : 0x80004001;  // E_NOTIMPL
    }

    public static int removeToast(String appId, String tag, String group) {
        if (!available()) return 0x80004001;
        dismissAndroidHeadsUp(appId, tag, group);
        return nativeRemoveToast(appId, tag, group);
    }

    public static int removeToastIfLaunch(String appId, String tag, String group, String launch) {
        return available() ? nativeRemoveToastIfLaunch(appId, tag, group, launch) : 0x80004001;
    }

    public static int clearToasts(String appId) {
        if (!available()) return 0x80004001;
        try { nativeClearAndroidHeadsUps(appId); }
        catch (UnsatisfiedLinkError unavailable) { /* Still remove the Windows notifications. */ }
        return nativeClearToasts(appId);
    }

    /**
     * Bridges notification to Windows Action Center WinRT toast, falling back to
     * Shell_NotifyIconW balloon notification with app icon and title.
     */
    public static int showNotificationBridge(String appId, String tag, String group,
            String title, String text, String iconPath, int id) {
        if (!available()) return 0x80004001;
        try {
            return nativeShowNotificationBridge(appId, tag, group, title, text, iconPath, id);
        } catch (Throwable t) {
            return 0x80004001;
        }
    }

    public static int cancelNotificationBridge(String appId, String tag, String group, int id) {
        dismissAndroidHeadsUp(appId, tag, group);
        if (!available()) return 0x80004001;
        try {
            return nativeCancelNotificationBridge(appId, tag, group, id);
        } catch (Throwable t) {
            return 0x80004001;
        }
    }

    /** The AppUserModelID's name and icon for its toasts (HKCU\Software\Classes\AppUserModelId). */
    public static int registerAppId(String appId, String displayName, String iconPath) {
        return available() ? nativeRegisterAppId(appId, displayName, iconPath) : 0x80004001;
    }

    public static int unregisterAppId(String appId) {
        return available() ? nativeUnregisterAppId(appId) : 0x80004001;
    }

    /**
     * Gesher's toast activator (ADR 0051): the CLSID that each app id names as its
     * CustomActivator, registered by the installer as a local server running
     * {@code gesher-app toast-activated}.
     */
    public static final String TOAST_ACTIVATOR_CLSID = "{C18D9445-A7F0-472E-985F-AC354EBEB660}";

    /**
     * Serves the toast activator from this process (COM class object): every click
     * ({@code singleUse} false, the system server) or one (the launcher COM started).
     * Returns the HRESULT (0: registered).
     */
    public static int registerToastActivator(boolean singleUse) {
        return available() ? nativeRegisterActivator(singleUse) : 0x80004001;
    }

    public static void revokeToastActivator() {
        if (available()) nativeRevokeActivator();
    }

    /**
     * Waits up to {@code timeoutMs} for a toast activation (the activator's or a toast's
     * Activated event): app id, tag, group, arguments; null on a time-out. For a process
     * that has no event listeners (the launcher).
     */
    public static String[] waitActivation(int timeoutMs) {
        if (!available()) return null;
        long deadline = android.os.SystemClock.uptimeMillis() + timeoutMs;
        while (true) {
            String[] a = nativeNextActivation();
            if (a != null) return a;
            long left = deadline - android.os.SystemClock.uptimeMillis();
            if (left <= 0) return null;
            nativeWaitEvents((int) Math.min(left, 1000));
        }
    }

    /** A drive-less path as Windows names it (with the current drive). */
    public static String fullPath(String path) {
        return available() ? nativeFullPath(path) : path;
    }

    /** Launches the default Windows handler/browser for the given URL. */
    public static boolean openUrl(String url) {
        if (DesktopFiles.enabled()) {
            try { return DesktopFiles.openUrl(url); }
            catch (java.io.IOException | UnsatisfiedLinkError unavailable) { return false; }
        }
        if (!available() || url == null) return false;
        try {
            return nativeOpenUrl(url);
        } catch (UnsatisfiedLinkError e) {
            return false;
        }
    }

    /**
     * The user's "Country or region" as an ISO 3166-1 alpha-2 code (GetUserDefaultGeoName,
     * else GetUserGeoID and GetGeoInfoW GEO_ISO2), or null when Windows has none (an M.49
     * area, a failure) or this runtime has no natives.
     */
    public static String homeRegion() {
        if (!available()) return null;
        try {
            return nativeHomeRegion();
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
    }

    /**
     * Whether Windows has a handler registered for the URI scheme (the current user's
     * default, AssocQueryStringW with ASSOCF_IS_PROTOCOL). False without the natives.
     */
    public static boolean hasUrlHandler(String scheme) {
        if (DesktopFiles.enabled()) {
            try { return DesktopFiles.hasUrlHandler(scheme); }
            catch (java.io.IOException | UnsatisfiedLinkError unavailable) { return false; }
        }
        if (!available() || scheme == null) return false;
        try {
            return nativeHasUrlHandler(scheme);
        } catch (UnsatisfiedLinkError e) {
            return false;
        }
    }

    /** Gesher's ACTION_DIAL review, with Cancel selected and a cancellable caller lifetime. */
    static boolean confirmDial(String packageName, String number, int ownerPid,
            java.util.function.BooleanSupplier active) {
        if (!available() || active == null || !active.getAsBoolean()) return false;
        try {
            return nativeConfirmDial(packageName, number, ownerPid, active);
        } catch (UnsatisfiedLinkError unavailable) {
            return false;
        }
    }

    /** Shows the native Windows folder picker dialog. Returns the selected folder path, or null. */
    public static String pickFolder(String title) {
        if (!available()) return null;
        try {
            return nativePickFolder(title);
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
    }

    /** Shows the native Windows file picker dialog. Returns the selected file path, or null. */
    public static String pickFile(String title) {
        if (!available()) return null;
        try {
            return nativePickFile(title);
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
    }

    /** Cancellable open/save/tree dialogs. A failed backend is an error, not a URI. */
    static String[] pickDocuments(int mode, String title, String suggestedName,
            String initialDirectory, String filter, String extension, boolean multiple,
            boolean localOnly, int ownerPid, java.util.function.BooleanSupplier active) throws java.io.IOException {
        if (DesktopFiles.enabled()) return DesktopFiles.pick(mode, title, suggestedName, initialDirectory,
                filter, extension, multiple, localOnly, ownerPid, active);
        if (!available()) throw new java.io.IOException("Windows document picker unavailable");
        try {
            return nativePickDocuments(mode, title, suggestedName, initialDirectory, filter,
                    extension, multiple, localOnly, ownerPid, active);
        } catch (UnsatisfiedLinkError unavailable) {
            throw new java.io.IOException("Windows document picker unavailable", unavailable);
        }
    }

    private static native String[] nativePickDocuments(int mode, String title, String suggestedName,
            String initialDirectory, String filter, String extension, boolean multiple,
            boolean localOnly, int ownerPid, java.util.function.BooleanSupplier active) throws java.io.IOException;

    /** Query the resolved Windows handle and volume, never infer locality from a path prefix. */
    static boolean isLocalDocument(String windowsPath) throws java.io.IOException {
        if (DesktopFiles.enabled()) return DesktopFiles.local(windowsPath);
        if (!available()) throw new java.io.IOException("Windows document locality check unavailable");
        try { return nativeIsLocalDocument(windowsPath); }
        catch (UnsatisfiedLinkError unavailable) {
            throw new java.io.IOException("Windows document locality check unavailable", unavailable);
        }
    }

    private static native boolean nativeIsLocalDocument(String windowsPath);

    /**
     * Shows a native preview dialog letting the user adjust zoom and pan for a selected camera
     * image. Returns {@code {scale, offsetX, offsetY}} when confirmed, an empty array when
     * cancelled, or {@code null} when the dialog is unavailable.
     */
    static float[] frameCameraImage(String title, String windowsPath, int frameWidth,
            int frameHeight, int ownerPid, java.util.function.BooleanSupplier active) {
        if (DesktopFiles.enabled()) {
            try { return DesktopFiles.nativeFrame(title, windowsPath, frameWidth, frameHeight, ownerPid, active); }
            catch (java.io.IOException | UnsatisfiedLinkError unavailable) { return null; }
        }
        if (!available()) return null;
        try {
            return nativeFrameCameraImage(title, windowsPath, frameWidth, frameHeight,
                    ownerPid, active);
        } catch (UnsatisfiedLinkError unavailable) {
            return null;
        }
    }

    private static native float[] nativeFrameCameraImage(String title, String windowsPath,
            int frameWidth, int frameHeight, int ownerPid,
            java.util.function.BooleanSupplier active);

    /** AppsUseLightTheme: 0 dark, 1 light, -1 missing/unreadable; never launches a process. */
    public static int appsUseLightTheme() {
        if (!available()) return -1;
        try { return nativeAppsUseLightTheme(); }
        catch (UnsatisfiedLinkError unavailable) { return -1; }
    }

    private static native int nativeAppsUseLightTheme();
    private static native long nativeStartEvents();
    private static native int nativeWaitEvents(int timeoutMs);
    private static native String[] nativeNextActivation();
    private static native String nativeClipboardText();
    private static native String nativeClipboardHtml();
    private static native byte[] nativeClipboardImage();
    private static native boolean nativeHasClipboardImage();
    private static native boolean nativeSetClipboard(String text, String html);
    private static native boolean nativeSetClipboardRich(String text, String html,
            byte[] imageBytes);
    private static native int nativeSetClipboardSequence(String text, String html);
    private static native int nativeSetClipboardRichSequence(String text, String html, byte[] image);
    private static native int nativeClearClipboardSequence();
    private static native boolean nativeRetainClipboardPublisher();
    private static native void nativeReleaseClipboardPublisher();
    private static native int nativeClipboardSequence();
    private static native long[] nativeForegroundProcess();
    private static native int nativeSessionLockState();
    private static native boolean nativeLockWorkstation();
    private static native int nativeAlarmWait(long utcMillis, boolean wakeup, int timeoutMs);
    private static native void nativeAlarmKick();
    private static native int[] nativePowerStatus();
    private static native boolean nativeKeepAwake(String reason, boolean system,
            boolean display);
    private static native long nativeIdleMillis();
    private static native long nativeJobIdleMillis();
    private static native int nativeSessionDisplayState();
    private static native int nativeNetworkState();
    private static native int[] nativeHardwareSummary();
    private static native int nativeGlEsVersion();
    private static native String nativeTimeZoneKeyName();
    private static native String nativeComputerName();
    private static native boolean nativeAndroidHeadsUpEnabled();
    private static native int nativeShowAndroidHeadsUp(String appId, String tag,
            String group, String appLabel, String title, String text, String iconPath,
            String launchArguments, String[] labels, String[] arguments, boolean high,
            boolean updateOnly);
    private static native void nativeDismissAndroidHeadsUp(String appId, String tag, String group);
    private static native void nativeClearAndroidHeadsUps(String appId);
    private static native int nativeShowToast(String appId, String tag, String group,
            String xml, boolean suppressPopup, boolean high);
    private static native int nativeRemoveToast(String appId, String tag, String group);
    private static native int nativeRemoveToastIfLaunch(String appId, String tag, String group, String launch);
    private static native int nativeClearToasts(String appId);
    private static native int nativeShowNotificationBridge(String appId, String tag,
            String group, String title, String text, String iconPath, int id);
    private static native int nativeCancelNotificationBridge(String appId, String tag,
            String group, int id);
    private static native int nativeRegisterAppId(String appId, String displayName,
            String iconPath);
    private static native int nativeUnregisterAppId(String appId);
    private static native String nativeFullPath(String path);
    private static native boolean nativeOpenUrl(String url);
    private static native String nativeHomeRegion();
    private static native boolean nativeHasUrlHandler(String scheme);
    private static native boolean nativeConfirmDial(String packageName, String number,
            int ownerPid, java.util.function.BooleanSupplier active);
    private static native String nativePickFolder(String title);
    private static native String nativePickFile(String title);
    /** The IANA id of a Windows time zone key name (Windows' icu.dll), or null. */
    public static String ianaZone(String windowsId) {
        if (!available() || windowsId == null) return null;
        try {
            return nativeIanaZone(windowsId);
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
    }

    private static native String nativeIanaZone(String windowsId);
    private static native int nativeRegisterActivator(boolean singleUse);
    private static native void nativeRevokeActivator();
}
