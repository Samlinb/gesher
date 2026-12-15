/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.location.Location;
import android.os.SystemClock;
import java.io.IOException;

/**
 * Windows' location service (desktop ILocation in the protected runtime, direct
 * WinRT elsewhere) backs {@link LocationManagerService}'s gps,
 * network and fused providers (docs/devices.md). Windows decides whether this desktop
 * program may have the location (Settings, Privacy &amp; security, Location: "Let desktop
 * apps access your location"); without that, or without a location service at all, the
 * providers it backs are disabled.
 */
public final class WindowsLocation {
    /** Geolocator.RequestAccessAsync's answers, and no location service. */
    public static final int UNAVAILABLE = -1;
    public static final int UNSPECIFIED = 0;
    public static final int ALLOWED = 1;
    public static final int DENIED = 2;

    /** Geolocator.LocationStatus: PositionStatus.Disabled, NotAvailable. */
    static final int STATUS_DISABLED = 3;
    static final int STATUS_NOT_AVAILABLE = 5;

    /** PositionSource names, by value (Windows.Devices.Geolocation). */
    private static final String[] SOURCES = {"cellular", "satellite", "wifi", "ip-address",
        "unknown", "default", "obfuscated"};

    private static final long ACCESS_REFRESH_MS = 10_000;
    private static final int MAX_PROMPTED_PACKAGES = 256;
    private static final Object PROMPT_LOCK = new Object();
    private static final java.util.Set<String> sPromptedPackages = new java.util.HashSet<>();
    private static boolean sPrompting;

    /** Replaced by tests; defaults to the native host prompt. */
    static volatile java.util.function.Predicate<String> sPromptEnable =
            WindowsLocation::promptOnHost;
    /** Replaced by tests; defaults to opening Windows Location settings. */
    static volatile java.util.function.Predicate<String> sOpenLocationSettings =
            WindowsHost::openUrl;
    /** Replaced by tests; null runs each prompt on its own daemon thread. */
    static volatile java.util.concurrent.Executor sPromptExecutor;

    private static volatile int sAccess = Integer.MIN_VALUE;
    private static volatile int sAccessHr;
    private static volatile int sStatus = -1;
    private static volatile long sAccessAt;
    private static boolean sRefreshing;

    private WindowsLocation() {
    }

    private static final int ACCESS_DENIED = 0x80070005;
    private static final int INVALID_DATA = 0x8007000D;

    /** A failed Windows location call, with its HRESULT. */
    public static final class WindowsException extends Exception {
        public final int hr;

        WindowsException(String what, int hr) {
            super(what + ": " + hresult(hr));
            this.hr = hr;
        }
    }

    public static String hresult(int hr) {
        return String.format("HRESULT 0x%08X", hr);
    }

    // A successful desktop response has a fixed shape. A provider failure
    // returns only its HRESULT. Transport errors are never permission grants.
    private static int result(String[] answer, int size) throws IOException {
        if (answer != null && answer.length > 0) {
            for (String value : answer) if (value == null) throw new IOException();
            int hr = Integer.parseInt(answer[0]);
            if ((hr == 0 && answer.length == size) || (hr < 0 && answer.length == 1)) return hr;
        }
        throw new IOException("Malformed desktop location reply");
    }

    /** Asks Windows now. This does not read a position. */
    public static int refreshAccess() {
        int[] hr = new int[1];
        int access;
        int status = -1;
        try {
            if (ProtectedRuntime.enabled()) {
                String[] answer = DesktopFiles.locationStatus();
                hr[0] = result(answer, 2);
                if (hr[0] == ACCESS_DENIED) {
                    access = DENIED;
                    status = STATUS_DISABLED;
                } else if (hr[0] < 0) {
                    access = UNAVAILABLE;
                } else {
                    // ILocation::GetReportStatus, REPORT_RUNNING or REPORT_INITIALIZING.
                    if ("4".equals(answer[1])) status = 0;
                    else if ("3".equals(answer[1])) status = 1;
                    else throw new IOException("Invalid location status");
                    access = ALLOWED;
                }
            } else {
                access = nativeAccess(hr);
                if (access != UNAVAILABLE) {
                    int[] statusHr = new int[1];
                    status = nativeStatus(statusHr);
                }
            }
        } catch (IOException | NumberFormatException e) {
            access = UNAVAILABLE;
            hr[0] = INVALID_DATA;
        } catch (UnsatisfiedLinkError e) {
            access = UNAVAILABLE;
            hr[0] = 0x80004001;  // E_NOTIMPL
        }
        synchronized (WindowsLocation.class) {
            sAccess = access;
            sAccessHr = hr[0];
            sStatus = status;
            sAccessAt = SystemClock.elapsedRealtime();
        }
        return access;
    }

    /** The access last seen; asked again in the background when it is old. */
    static int access() {
        if (sAccess == Integer.MIN_VALUE) return refreshAccess();
        boolean refresh = false;
        synchronized (WindowsLocation.class) {
            if (!sRefreshing && SystemClock.elapsedRealtime() - sAccessAt > ACCESS_REFRESH_MS) {
                sRefreshing = true;
                refresh = true;
            }
        }
        if (refresh) {
            Thread t = new Thread(() -> {
                try {
                    refreshAccess();
                } finally {
                    synchronized (WindowsLocation.class) {
                        sRefreshing = false;
                    }
                }
            }, "windows-location-access");
            t.setDaemon(true);
            t.start();
        }
        return sAccess;
    }

    /** Whether Windows gives positions to this program now. */
    static boolean enabled() {
        return access() == ALLOWED && sStatus != STATUS_DISABLED
                && sStatus != STATUS_NOT_AVAILABLE;
    }

    /** "allowed", "denied (HRESULT ...)" and so on, with the location status. */
    public static String describe() {
        int access = sAccess == Integer.MIN_VALUE ? refreshAccess() : sAccess;
        String name;
        switch (access) {
            case ALLOWED: name = "allowed"; break;
            case DENIED: name = "denied"; break;
            case UNSPECIFIED: name = "unspecified"; break;
            default: name = "unavailable (" + hresult(sAccessHr) + ")"; break;
        }
        return name + ", status " + statusName(sStatus);
    }

    static String statusName(int status) {
        switch (status) {
            case 0: return "ready";
            case 1: return "initializing";
            case 2: return "no data";
            case 3: return "disabled";
            case 4: return "not initialized";
            case 5: return "not available";
            default: return "unknown";
        }
    }

    // An earlier GPS/network/passive fix must not survive revocation of the
    // desktop user's Windows permission, even within the status refresh interval.
    static boolean mayUseCached(Location location) {
        return location.isMock() || !ProtectedRuntime.enabled()
                || (refreshAccess() == ALLOWED && sStatus == 0);
    }

    private static int desktopFix(boolean high, long maxAgeMs, long timeoutMs, double[] v)
            throws IOException {
        String[] answer = DesktopFiles.locationFix(high, maxAgeMs, timeoutMs);
        int hr = result(answer, 9);
        if (hr == ACCESS_DENIED) {
            synchronized (WindowsLocation.class) {
                sAccess = DENIED;
                sStatus = STATUS_DISABLED;
                sAccessHr = hr;
                sAccessAt = SystemClock.elapsedRealtime();
            }
        }
        if (hr < 0) return hr;
        for (int i = 0; i < 7; i++) v[i] = Double.parseDouble(answer[i + 1]);
        v[7] = Long.parseLong(answer[8]);
        v[8] = -1; // no claim about which sensor Windows used
        if (!(Math.abs(v[0]) <= 90 && Math.abs(v[1]) <= 180 && v[2] >= 0 && v[2] <= Float.MAX_VALUE)
                || Double.isInfinite(v[3]) || Double.isInfinite(v[4]) || v[4] < 0 || v[4] > Float.MAX_VALUE
                || v[5] < 0 || v[5] > 360 || v[6] < 0 || v[6] > Float.MAX_VALUE
                || v[7] <= 0 || v[7] > System.currentTimeMillis()) return INVALID_DATA;
        return 0;
    }

    /**
     * One position from Windows (blocks up to {@code timeoutMs}), as a Location of
     * {@code provider}. {@code high}: DesiredAccuracy High (satellites when there are any).
     */
    public static Location fix(String provider, boolean high, long maxAgeMs, long timeoutMs)
            throws WindowsException {
        double[] v = new double[9];
        int hr;
        try {
            hr = ProtectedRuntime.enabled()
                    ? desktopFix(high, maxAgeMs, timeoutMs, v)
                    : nativeGetFix(high, maxAgeMs, timeoutMs, v);
        } catch (IOException | NumberFormatException e) {
            throw new WindowsException("Desktop location", INVALID_DATA);
        } catch (UnsatisfiedLinkError e) {
            throw new WindowsException("Windows location", 0x80004001);
        }
        if (hr < 0) throw new WindowsException("Windows location", hr);
        Location l = new Location(provider);
        l.setLatitude(v[0]);
        l.setLongitude(v[1]);
        l.setAccuracy((float) Math.max(v[2], 0));
        if (!Double.isNaN(v[3])) l.setAltitude(v[3]);
        if (!Double.isNaN(v[4])) l.setVerticalAccuracyMeters((float) v[4]);
        if (!Double.isNaN(v[5])) l.setBearing((float) v[5]);
        if (!Double.isNaN(v[6])) l.setSpeed((float) v[6]);
        long now = System.currentTimeMillis();
        long time = v[7] > 0 ? (long) v[7] : now;
        l.setTime(time);
        // The fix's age on the elapsed-realtime clock (never in the future).
        long age = Math.max(0, now - time);
        l.setElapsedRealtimeNanos(Math.max(0,
                SystemClock.elapsedRealtimeNanos() - age * 1_000_000L));
        int source = (int) v[8];
        if (source >= 0 && source < SOURCES.length) {
            android.os.Bundle extras = new android.os.Bundle();
            extras.putString("windowsPositionSource", SOURCES[source]);
            l.setExtras(extras);
        }
        return l;
    }

    /**
     * Whether Windows has a GNSS receiver (a present device of the GNSS driver class,
     * which Windows' location service uses for high-accuracy positions). False without
     * Gesher's natives or when Windows cannot be asked.
     */
    public static boolean hasGnssReceiver() {
        int[] hr = new int[1];
        boolean present;
        try {
            present = nativeHasGnss(hr);
        } catch (UnsatisfiedLinkError e) {
            return false;  // Not Gesher's runtime: no receiver to report.
        }
        if (hr[0] != 0) {
            System.err.println("location: no GNSS receiver list from Windows: " + hresult(hr[0]));
        }
        return present;
    }

    /**
     * Prompts the user once per package per boot (off the caller's Binder thread) when an
     * Android app with location access is blocked because Windows Location is off, offering
     * to open Windows Location settings ({@code ms-settings:privacy-location}).
     */
    static void maybePromptEnable(String packageName, String appLabel) {
        if (packageName == null || packageName.isEmpty()) return;
        access();
        synchronized (WindowsLocation.class) {
            // A missing provider or an unknown access result cannot be fixed by
            // assuming that the user disabled location in Windows Settings.
            if (sAccess != DENIED && sStatus != STATUS_DISABLED) return;
        }
        synchronized (PROMPT_LOCK) {
            if (sPrompting || sPromptedPackages.contains(packageName)
                    || sPromptedPackages.size() >= MAX_PROMPTED_PACKAGES) {
                return;
            }
            sPromptedPackages.add(packageName);
            sPrompting = true;
        }
        final String label = sanitizeLabel(appLabel, packageName);
        Runnable task = () -> {
            try {
                SystemServer.log("WindowsLocation: " + packageName
                        + " blocked because Windows location is off (" + describe() + ")");
                if (sPromptEnable.test(label)) {
                    boolean opened = sOpenLocationSettings.test("ms-settings:privacy-location");
                    SystemServer.log("WindowsLocation: Windows location settings "
                            + (opened ? "opened" : "unavailable"));
                }
            } catch (RuntimeException | LinkageError e) {
                SystemServer.log("WindowsLocation: prompt unavailable: "
                        + e.getClass().getSimpleName());
            } finally {
                synchronized (PROMPT_LOCK) {
                    sPrompting = false;
                }
            }
        };
        try {
            java.util.concurrent.Executor executor = sPromptExecutor;
            if (executor != null) {
                executor.execute(task);
            } else {
                Thread t = new Thread(task, "windows-location-prompt");
                t.setDaemon(true);
                t.start();
            }
        } catch (RuntimeException | Error e) {
            synchronized (PROMPT_LOCK) {
                sPrompting = false;
            }
            throw e;
        }
    }

    static void resetPromptStateForTests() {
        synchronized (PROMPT_LOCK) {
            sPromptedPackages.clear();
            sPrompting = false;
        }
    }

    private static boolean promptOnHost(String appLabel) {
        AccountSecretStore.ensureLoaded();
        return nativePromptEnable(appLabel);
    }

    private static String sanitizeLabel(String appLabel, String fallback) {
        String raw = (appLabel != null && !appLabel.isEmpty()) ? appLabel : fallback;
        StringBuilder out = new StringBuilder(Math.min(raw.length(), 256));
        for (int i = 0; i < raw.length() && out.length() < 256; i++) {
            char c = raw.charAt(i);
            out.append(Character.isISOControl(c) ? ' ' : c);
        }
        return out.length() > 0 ? out.toString() : fallback;
    }

    private static native boolean nativePromptEnable(String appLabel);

    private static native boolean nativeHasGnss(int[] hr);

    private static native int nativeAccess(int[] hr);

    private static native int nativeStatus(int[] hr);

    private static native int nativeGetFix(boolean high, long maxAgeMs, long timeoutMs,
            double[] out);
}
