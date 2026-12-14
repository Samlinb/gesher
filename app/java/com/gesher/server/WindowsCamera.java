/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.util.Size;

import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Base64;
import java.util.Collections;
import java.util.List;

/**
 * The PC's cameras (Media Foundation's video capture devices, compat/devices/camera_mf.cc)
 * and, with GESHER_CAMERA_TEST set, a test camera of known frames: the devices behind
 * {@link CameraService} (docs/devices.md). Frames are NV12.
 */
public final class WindowsCamera {
    /**
     * One capture device: its Windows id, name, the frame sizes it offers (with the fastest
     * frame rate it offers at each, {@link #minFrameDurationNs}) and whether its focus
     * really runs automatically ({@link #autofocus}).
     */
    public static final class Device {
        /**
         * The frame duration assumed for a size whose native types state no rate (Media
         * Foundation's capture types carry MF_MT_FRAME_RATE), and of the selected-image
         * camera, whose frames are paced at 30 a second ({@link Capture#ofFrame}).
         */
        public static final long DEFAULT_FRAME_DURATION_NS = 33_333_334L;

        public final String id;
        public final String name;
        public final List<Size> sizes;
        /**
         * For each of {@link #sizes}: the shortest frame duration in nanoseconds of the
         * fastest rate the device's native media types offer at that size, which is the
         * rate {@link #open} configures (compat/devices/camera_mf.cc's NativeModes).
         */
        private final long[] mMinFrameDurationsNs;
        /** For each of {@link #sizes}: every rate's frame duration, fastest first. */
        private final long[][] mFrameDurationsNs;
        public final boolean test;
        /**
         * The driver's focus control offers automatic focus and a manual lens position
         * (compat/devices/camera_mf.cc's HasAutofocus), so Gesher can run, observe and lock
         * it. False for a fixed-focus camera and always for the test camera.
         */
        public final boolean autofocus;
        private final boolean rear;

        Device(String id, String name, List<Size> sizes, boolean rear) {
            this(id, name, sizes, rear, false);
        }

        Device(String id, String name, List<Size> sizes, boolean rear, boolean autofocus) {
            this(id, name, sizes, (long[][]) null, rear, autofocus);
        }

        /** {@code minFrameDurationsNs}: per size, as {@link #minFrameDurationNs}; null: default. */
        Device(String id, String name, List<Size> sizes, long[] minFrameDurationsNs,
                boolean rear, boolean autofocus) {
            this(id, name, sizes, single(minFrameDurationsNs, sizes.size()), rear, autofocus);
        }

        private static long[][] single(long[] durations, int n) {
            long[][] out = new long[n][];
            for (int i = 0; i < n; i++) {
                long d = durations != null && i < durations.length ? durations[i] : 0;
                out[i] = d > 0 ? new long[] {d} : new long[0];
            }
            return out;
        }

        /**
         * {@code frameDurationsNs}: per size, every rate's frame duration, fastest first
         * (empty or null: the default rate).
         */
        Device(String id, String name, List<Size> sizes, long[][] frameDurationsNs,
                boolean rear, boolean autofocus) {
            this.id = id;
            this.name = name;
            this.sizes = Collections.unmodifiableList(new ArrayList<>(sizes));
            mMinFrameDurationsNs = new long[sizes.size()];
            mFrameDurationsNs = new long[sizes.size()][];
            for (int i = 0; i < mMinFrameDurationsNs.length; i++) {
                long[] all = frameDurationsNs != null && i < frameDurationsNs.length
                        && frameDurationsNs[i] != null && frameDurationsNs[i].length > 0
                        && frameDurationsNs[i][0] > 0
                        ? frameDurationsNs[i].clone() : new long[] {DEFAULT_FRAME_DURATION_NS};
                java.util.Arrays.sort(all);
                mFrameDurationsNs[i] = all;
                mMinFrameDurationsNs[i] = all[0];
            }
            this.test = "gesher-test".equals(id);
            this.rear = rear;
            this.autofocus = autofocus && !test;
        }

        public boolean isRearFacing() {
            return test || rear;
        }

        /** Whether the device offers frames of exactly {@code size}. */
        public boolean offers(Size size) {
            return sizes.contains(size);
        }

        /**
         * The shortest frame duration (ns) the device delivers {@code size} at, or 0 when it
         * does not offer that size.
         */
        public long minFrameDurationNs(Size size) {
            int i = sizes.indexOf(size);
            return i < 0 ? 0 : mMinFrameDurationsNs[i];
        }

        /**
         * Every frame duration (ns) the device offers {@code size} at, fastest first (the
         * rates {@link Capture#setFrameRate} chooses among); empty for a size not offered.
         */
        public long[] frameDurationsNs(Size size) {
            int i = sizes.indexOf(size);
            return i < 0 ? new long[0] : mFrameDurationsNs[i].clone();
        }
    }

    private static volatile List<Device> sDevices;

    private WindowsCamera() {
    }

    /** The devices (found once per process). Empty without Gesher's natives. */
    public static List<Device> devices() {
        List<Device> devices = sDevices;
        if (devices != null) return devices;
        List<Device> found = new ArrayList<>();
        String rearSelection = System.getenv("GESHER_CAMERA_REAR_ID");
        if (rearSelection == null || rearSelection.isEmpty()) {
            String desktop = System.getenv("GESHER_DESKTOP_RESOURCES");
            if (desktop != null && !desktop.isEmpty()) {
                try (var input = java.nio.file.Files.newInputStream(
                        java.nio.file.Path.of(desktop, "camera-rear"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                    byte[] bytes = input.readNBytes(65537);
                    if (bytes.length <= 65536) {
                        String value = new String(bytes, StandardCharsets.UTF_8);
                        if (value.startsWith("\ufeff")) value = value.substring(1);
                        value = value.trim();
                        String key = value.startsWith(BOTH_PREFIX)
                                ? value.substring(BOTH_PREFIX.length()) : value;
                        if (key.matches("[A-Za-z0-9_-]+")) rearSelection = value;
                    }
                } catch (java.io.IOException | RuntimeException unavailable) {
                    // The documented front-facing desktop default still applies.
                }
            }
        }
        boolean hasSelection = rearSelection != null && !rearSelection.isEmpty();
        String testEnv = System.getenv("GESHER_CAMERA_TEST");
        boolean testCameraEnabled = testEnv != null && !testEnv.isEmpty() && !"0".equals(testEnv);
        try {
            found = resolveDevices(nativeList(), rearSelection, hasSelection, testCameraEnabled);
        } catch (UnsatisfiedLinkError e) {
            // Not Gesher's runtime: no cameras.
        }
        devices = Collections.unmodifiableList(found);
        sDevices = devices;
        return devices;
    }

    /**
     * Parses real devices with an explicit rear-mounting choice; enumeration implies no facing.
     * A line is the id, the name, {@code WxH@D/D2...,WxH@D,...} (D: the size's shortest
     * frame duration in ns, then its other rates', left out when Windows states no rate)
     * and the flags, separated by tabs (devices_jni.cc); the flag {@code af}
     * marks real autofocus. A line without flags (older natives) has fixed focus, and the
     * test camera has fixed focus whatever its line says.
     */
    static List<Device> resolveDevices(String[] lines, String rearSelection,
            boolean hasSelection, boolean testCameraEnabled) {
        List<Device> found = new ArrayList<>();
        if (lines == null) return found;
        // "both:<key>": the user's choice that one camera serves as the front and the
        // rear camera (a computer with a single camera, for apps that need either). It
        // is listed twice, front then rear; both ids open the same Windows device.
        boolean both = hasSelection && rearSelection.startsWith(BOTH_PREFIX);
        if (both) rearSelection = rearSelection.substring(BOTH_PREFIX.length());
        for (String line : lines) {
            String[] f = line.split("\t", -1);
            if (f.length < 3) continue;
            List<Size> sizes = new ArrayList<>();
            List<long[]> durations = new ArrayList<>();
            for (String s : f[2].split(",")) {
                int x = s.indexOf('x');
                if (x <= 0) continue;
                int at = s.indexOf('@', x);
                Size size = new Size(Integer.parseInt(s.substring(0, x)),
                        Integer.parseInt(s.substring(x + 1, at < 0 ? s.length() : at)));
                if (sizes.contains(size)) continue;
                sizes.add(size);
                long[] rates = new long[0];
                if (at >= 0) {
                    List<Long> parsed = new ArrayList<>();
                    for (String part : s.substring(at + 1).split("/")) {
                        if (!part.isEmpty()) parsed.add(Long.parseLong(part));
                    }
                    rates = new long[parsed.size()];
                    for (int r = 0; r < rates.length; r++) rates[r] = parsed.get(r);
                }
                durations.add(rates);
            }
            if (sizes.isEmpty()) continue;
            long[][] frameDurations = durations.toArray(new long[0][]);
            boolean isTest = "gesher-test".equals(f[0]);
            if (isTest && !testCameraEnabled) continue;
            boolean rear = false;
            if (!isTest) {
                if (hasSelection) {
                    rear = rearSelection.equals(selectionKey(f[0]));
                }
            }
            boolean autofocus = false;
            if (!isTest && f.length > 3) {
                for (String flag : f[3].split(",")) {
                    if ("af".equals(flag)) autofocus = true;
                }
            }
            if (both && rear) found.add(new Device(f[0], f[1], sizes, frameDurations, false, autofocus));
            found.add(new Device(f[0], f[1], sizes, frameDurations, rear, autofocus));
        }
        return found;
    }

    /** The rear camera setting's prefix for a camera that is both front and rear. */
    static final String BOTH_PREFIX = "both:";

    static String selectionKey(String windowsId) {
        // The symbolic link survives enumeration order changes. Encode it for the
        // runtime's narrow Windows environment, including any Unicode characters.
        return Base64.getUrlEncoder().withoutPadding().encodeToString(
                windowsId.getBytes(StandardCharsets.UTF_8));
    }

    /** What Media Foundation answered, for the logs. */
    public static String status() {
        try {
            return nativeStatus();
        } catch (UnsatisfiedLinkError e) {
            return "no camera natives";
        }
    }

    /** An open device: NV12 frames of {@link #width} x {@link #height}. */
    public static final class Capture implements AutoCloseable {
        private long mHandle;
        private long mRetiredHandle;
        private int mReaders;
        /** A selected image's frame (CameraImageSource), repeated instead of a device's. */
        private final byte[] mFrame;
        private volatile boolean mFrameClosed;
        public final int width;
        public final int height;
        /**
         * The frame duration (ns) of the rate the device is configured at, as Media
         * Foundation reports it after configuring or {@link #setFrameRate}; 0 when it states
         * none.
         */
        public volatile long frameDurationNs;

        private Capture(long handle, int width, int height) {
            this(handle, width, height, 0);
        }

        private Capture(long handle, int width, int height, long frameDurationNs) {
            mHandle = handle;
            mFrame = null;
            this.width = width;
            this.height = height;
            this.frameDurationNs = frameDurationNs;
        }

        private Capture(byte[] frame, int width, int height) {
            mFrame = frame;
            this.width = width;
            this.height = height;
            this.frameDurationNs = Device.DEFAULT_FRAME_DURATION_NS;
        }

        /**
         * A capture whose every frame is {@code nv12} ({@code width} x {@code height}), paced
         * at 30 frames a second: the image the user selected instead of a camera's view
         * (CameraImageSource, the Control Center's image-picker setting). No focus control.
         */
        static Capture ofFrame(byte[] nv12, int width, int height) {
            if (width <= 0 || height <= 0 || nv12.length < width * height * 3 / 2) {
                throw new IllegalArgumentException("NV12 frame does not match " + width + "x" + height);
            }
            return new Capture(nv12, width, height);
        }

        /** A selected image's frames ({@link #ofFrame}): no lens, fixed focus. */
        public boolean isFrame() {
            return mFrame != null;
        }

        /** The next frame into {@code nv12}; blocks until there is one. 0 or an HRESULT. */
        public int read(byte[] nv12) {
            if (mFrame != null) {
                if (mFrameClosed) return 0x80004004;  // E_ABORT
                try {
                    Thread.sleep(33);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return 0x80004004;
                }
                if (mFrameClosed) return 0x80004004;
                System.arraycopy(mFrame, 0, nv12, 0, Math.min(nv12.length, mFrame.length));
                return 0;
            }
            long handle;
            synchronized (this) {
                if (mHandle == 0) return 0x80004004;  // E_ABORT
                handle = mHandle;
                ++mReaders;
            }
            try {
                return nativeRead(handle, nv12);
            } finally {
                long retired = 0;
                synchronized (this) {
                    if (--mReaders == 0) {
                        retired = mRetiredHandle;
                        mRetiredHandle = 0;
                    }
                }
                if (retired != 0) nativeClose(retired);
            }
        }

        /**
         * Selects, at the open size, the native type for an AE target FPS range topping at
         * {@code maxFps}: the fastest rate not above it, else the slowest (AOSP's external
         * camera HAL, per request). 0, 1 when every rate is faster than {@code maxFps}, or an
         * HRESULT; {@link #frameDurationNs} follows. On the capture thread, between reads.
         */
        public int setFrameRate(int maxFps) {
            if (mFrame != null) return 0;  // a selected image: its own 30 a second pace
            long handle;
            synchronized (this) {
                if (mHandle == 0) return 0x80004004;  // E_ABORT
                handle = mHandle;
                ++mReaders;
            }
            try {
                int[] out = new int[2];
                int hr = nativeSetRate(handle, maxFps, out);
                if (hr < 0) return hr;
                if (out[0] > 0) frameDurationNs = out[0] & 0xffffffffL;
                return out[1] != 0 ? 0 : 1;
            } catch (UnsatisfiedLinkError e) {
                return 0x80004001;  // E_NOTIMPL
            } finally {
                long retired = 0;
                synchronized (this) {
                    if (--mReaders == 0) {
                        retired = mRetiredHandle;
                        mRetiredHandle = 0;
                    }
                }
                if (retired != 0) nativeClose(retired);
            }
        }

        /** {@link #focus}'s operations (compat/devices/camera_mf.h's FocusOp). */
        public static final int FOCUS_GET = 0, FOCUS_AUTO = 1, FOCUS_LOCK = 2;

        /**
         * Controls the device's focus: {@link #FOCUS_GET} reads the lens position,
         * {@link #FOCUS_AUTO} turns the driver's automatic focus on, {@link #FOCUS_LOCK}
         * turns it off with the lens kept where it is. {@code out} (two values, may be null)
         * receives the lens position and the driver's flags (1 auto, 2 manual) afterwards.
         * 0 or an HRESULT (E_NOTIMPL without a focus control, as for the test camera).
         */
        public int focus(int op, int[] out) {
            if (mFrame != null) return mFrameClosed ? 0x80004004 : 0x80004001;  // E_NOTIMPL
            long handle;
            synchronized (this) {
                if (mHandle == 0) return 0x80004004;  // E_ABORT
                handle = mHandle;
                ++mReaders;
            }
            try {
                return nativeFocus(handle, op, out);
            } catch (UnsatisfiedLinkError e) {
                return 0x80004001;  // E_NOTIMPL
            } finally {
                long retired = 0;
                synchronized (this) {
                    if (--mReaders == 0) {
                        retired = mRetiredHandle;
                        mRetiredHandle = 0;
                    }
                }
                if (retired != 0) nativeClose(retired);
            }
        }

        @Override
        public void close() {
            if (mFrame != null) {
                mFrameClosed = true;
                return;
            }
            long handle;
            synchronized (this) {
                if (mHandle == 0) return;
                handle = mHandle;
                mHandle = 0;
                // ReadSample may block. Close rejects new reads immediately,
                // while the last admitted reader releases the native pointer.
                if (mReaders != 0) {
                    mRetiredHandle = handle;
                    handle = 0;
                }
            }
            if (handle != 0) nativeClose(handle);
        }
    }

    /** A failure to open a device, with its HRESULT. */
    public static final class OpenException extends Exception {
        public final int hr;

        OpenException(String id, int hr) {
            super("opening camera " + id + ": " + String.format("HRESULT 0x%08X", hr));
            this.hr = hr;
        }
    }

    /** Opens {@code id} at its offered size nearest to {@code width} x {@code height}. */
    public static Capture open(String id, int width, int height) throws OpenException {
        return open(id, width, height, null);
    }

    static Capture open(String id, int width, int height, String attributionTag) throws OpenException {
        int[] out = new int[4];
        long handle;
        try {
            handle = nativeOpen(id, width, height, attributionTag, out);
        } catch (UnsatisfiedLinkError e) {
            throw new OpenException(id, 0x80004001);
        }
        if (handle == 0) throw new OpenException(id, out[2]);
        return new Capture(handle, out[0], out[1], out[3] & 0xffffffffL);
    }

    private static native String[] nativeList();

    private static native String nativeStatus();

    private static native long nativeOpen(String id, int width, int height, String attributionTag, int[] out);

    private static native int nativeRead(long handle, byte[] nv12);

    private static native int nativeFocus(long handle, int op, int[] out);

    private static native int nativeSetRate(long handle, int maxFps, int[] out);

    private static native void nativeClose(long handle);
}
