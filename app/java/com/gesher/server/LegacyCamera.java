/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.app.ActivityThread;
import android.app.Application;
import android.hardware.Camera;
import android.os.Binder;
import android.os.RemoteException;
import android.util.Size;
import android.view.Surface;

import java.lang.ref.Cleaner;
import java.lang.reflect.Method;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.WeakHashMap;

/**
 * The legacy {@code android.hardware.Camera} over the same devices as Camera2 (hwsvc2 track,
 * ADR 0051): {@link WindowsCamera}'s Media Foundation capture devices (and GESHER_CAMERA_TEST's
 * test camera), in the app's process. compat/devices/camera_frames.cc's natives of
 * android.hardware.Camera call these methods; events go back through Camera's
 * postEventFromNative, as libcameraservice's client does.
 *
 * <p>A device is camera {@code i} in Windows' order (the test camera last); a PC's camera
 * faces the user (CAMERA_FACING_FRONT), the test camera is BACK; the orientation follows the
 * display rotation of the Activity using the camera (CameraService.sensorOrientation). Opening
 * needs a current CAMERA permission grant, else "Fail to connect to camera service". Parameters: the
 * device's sizes for preview, picture and video, preview formats NV21 (yuv420sp, the
 * default) and YV12, 30 fps, fixed focus (or, for a camera whose driver really focuses
 * automatically, the focus modes auto, continuous-video and continuous-picture run by
 * {@link CameraAutoFocus}), no flash, no zoom, no face detection, JPEG
 * pictures and thumbnails. Preview frames go to the preview callback (NV21 or YV12; with
 * callback buffers when the app adds them) and to a preview surface that has a native
 * window ({@code setPreviewDisplay}: frames drawn as RGBA, as Camera2's are);
 * {@code setPreviewTexture}: the same through a Surface over the SurfaceTexture (surfaces
 * track, ADR 0056). {@code takePicture} sends the shutter, a null raw image, a postview if asked and
 * the JPEG at the picture size, then the preview stops, as on Android. {@code autoFocus}
 * answers success at once in a mode without autofocus (fixed focus, as Android documents);
 * in an autofocus mode it is CONTROL_AF_TRIGGER_START for the preview's state machine and
 * answers once the lens is locked: success when the scan converged, failure when it did not.
 * {@code cancelAutoFocus} is AF_TRIGGER_CANCEL and drops a pending answer.
 */
public final class LegacyCamera {
    private static final int MSG_ERROR = 0x001;
    private static final int MSG_SHUTTER = 0x002;
    private static final int MSG_FOCUS = 0x004;
    private static final int MSG_PREVIEW_FRAME = 0x010;
    private static final int MSG_POSTVIEW_FRAME = 0x040;
    private static final int MSG_RAW_IMAGE = 0x080;
    private static final int MSG_COMPRESSED_IMAGE = 0x100;
    private static final int ENODEV = 19;
    private static final int AF_TRIGGER_IDLE =
            android.hardware.camera2.CameraMetadata.CONTROL_AF_TRIGGER_IDLE;
    private static final int AF_TRIGGER_START =
            android.hardware.camera2.CameraMetadata.CONTROL_AF_TRIGGER_START;
    private static final int AF_TRIGGER_CANCEL =
            android.hardware.camera2.CameraMetadata.CONTROL_AF_TRIGGER_CANCEL;
    private static final int EACCES = 13;

    private LegacyCamera() {
    }

    private static List<WindowsCamera.Device> devices() {
        return CameraService.get().devices();
    }

    private static void log(String message) {
        CameraService.log("legacy Camera: " + message);
    }

    // --- static: the cameras --------------------------------------------------------------

    public static int count() {
        return devices().size();
    }

    public static void info(int id, Camera.CameraInfo info) {
        List<WindowsCamera.Device> d = devices();
        if (id < 0 || id >= d.size()) throw new RuntimeException("Unknown camera ID");
        boolean rear = d.get(id).isRearFacing();
        info.facing = rear ? Camera.CameraInfo.CAMERA_FACING_BACK
                : Camera.CameraInfo.CAMERA_FACING_FRONT;
        info.orientation = CameraService.sensorOrientation(rear);
        info.canDisableShutterSound = true;
    }

    // --- one open camera ------------------------------------------------------------------

    private static final class Session {
        final Object weakThis;
        final WindowsCamera.Device device;
        final Map<String, String> params = new LinkedHashMap<>();
        final ArrayDeque<byte[]> buffers = new ArrayDeque<>();
        Surface previewSurface;
        Surface textureSurface;  // setPreviewTexture's (released when replaced)
        boolean callback;
        boolean manualBuffers;
        boolean frameInFlight;
        long callbackGeneration;
        Thread preview;
        volatile boolean previewing;
        WindowsCamera.Capture capture;
        WindowsCamera.Capture picture;
        CameraService.CameraAccess access;
        Cleaner.Cleanable cleanup;
        volatile boolean retired;
        boolean openingPreview;
        /** Device opens in flight; retire waits for them so their devices close first. */
        int opening;
        boolean takingPicture;
        long previewGeneration;
        int sourceUsers;
        /** A PC camera stays selected; each explicit preview start can select a new image. */
        CameraImageSource.Choice sourceChoice = new CameraImageSource.Choice();
        int audioRestriction;
        /** The AF trigger for the preview's next frame (CONTROL_AF_TRIGGER_*). */
        int afTrigger = AF_TRIGGER_IDLE;
        /** autoFocus waits for a locked state. */
        boolean focusPending;
        /** The autoFocus call {@link #focusPending} answers (each call a new one). */
        long focusRequest;
        /** The autoFocus call whose START a preview frame has handed to the AF machine. */
        long focusStarted;
        /** The preview's AF ended locked (takePicture keeps the lens there). */
        boolean focusLocked;

        Session(Object weakThis, WindowsCamera.Device device) {
            this.weakThis = weakThis;
            this.device = device;
        }
    }

    private static final Map<Camera, Session> sSessions = new WeakHashMap<>();

    private static final class Cleanup {
        static final Cleaner CLEANER = Cleaner.create();
    }

    /**
     * The open session, or null once the camera service disconnected it (revoked access,
     * {@code CAMERA_ERROR_DISABLED}). Only a released camera throws here, as Android's JNI.
     */
    private static Session opened(Camera camera) {
        synchronized (sSessions) {
            Session s = sSessions.get(camera);
            if (s == null) throw new RuntimeException("Camera is being used after Camera.release() was called");
            return s.retired ? null : s;
        }
    }

    /**
     * The session for a call whose Android JNI fails on a disconnected camera: the call
     * throws {@code failure}, as android.hardware.Camera does once its service connection
     * is gone.
     */
    private static Session session(Camera camera, String failure) {
        Session s = opened(camera);
        if (s == null) throw new RuntimeException(failure);
        return s;
    }

    private static Session session(Camera camera) {
        return session(camera, "Camera is disconnected");
    }

    private static Method sPost;

    /** Camera events; image previews also validate ownership on the app's event Looper. */
    private static void post(Session s, int what, int arg1, int arg2, Object obj) {
        boolean trackInFlight = false;
        boolean imagePreview = false;
        if (what == MSG_PREVIEW_FRAME) {
            synchronized (s) {
                if (!s.manualBuffers) {
                    s.frameInFlight = true;
                    trackInFlight = true;
                }
            }
        }
        try {
            if (what == MSG_PREVIEW_FRAME && s.capture != null && s.capture.isFrame()) {
                imagePreview = true;
                WindowsCamera.Capture capture = s.capture;
                long previewGeneration = s.previewGeneration;
                long callbackGeneration = s.callbackGeneration;
                boolean manual = s.manualBuffers;
                CameraImagePreviewEvents.post(s.weakThis, (byte[]) obj, () -> {
                    synchronized (s) {
                        return !s.retired && s.previewing && s.capture == capture
                                && s.previewGeneration == previewGeneration && s.callback
                                && s.callbackGeneration == callbackGeneration;
                    }
                }, () -> {
                    synchronized (s) {
                        // This callback never reached the app. A queued manual buffer
                        // is still ours; return it so the next image can use it. Never
                        // reclaim a buffer whose callback has already been dispatched.
                        if (manual && !s.retired && s.manualBuffers
                                && s.callbackGeneration == callbackGeneration) {
                            s.buffers.addFirst((byte[]) obj);
                        }
                    }
                });
                return;
            }
            Method m = sPost;
            if (m == null) {
                m = Camera.class.getDeclaredMethod("postEventFromNative", Object.class,
                        int.class, int.class, int.class, Object.class);
                m.setAccessible(true);
                sPost = m;
            }
            m.invoke(null, s.weakThis, what, arg1, arg2, obj);
        } catch (ReflectiveOperationException | RuntimeException e) {
            if (trackInFlight) {
                synchronized (s) {
                    s.frameInFlight = false;
                }
            }
            Throwable cause = e instanceof java.lang.reflect.InvocationTargetException && e.getCause() != null
                    ? e.getCause() : e;
            log("posting event " + what + " failed: " + cause);
            if (imagePreview) {
                post(s, MSG_ERROR, 1, 0, null);
                throw new IllegalStateException("Cannot queue image preview callback", e);
            }
        }
    }

    private static String sizes(List<Size> sizes) {
        StringBuilder b = new StringBuilder();
        for (Size z : sizes) {
            if (b.length() > 0) b.append(',');
            b.append(z.getWidth()).append('x').append(z.getHeight());
        }
        return b.toString();
    }

    private static void defaults(Session s) {
        List<Size> sizes = s.device.sizes;
        Size first = sizes.get(0);
        String size = first.getWidth() + "x" + first.getHeight();
        String all = sizes(sizes);
        Map<String, String> p = s.params;
        p.put("preview-size", size);
        p.put("preview-size-values", all);
        p.put("preview-format", "yuv420sp");
        p.put("preview-format-values", "yuv420sp,yuv420p");
        p.put("preview-frame-rate", "30");
        p.put("preview-frame-rate-values", "30");
        p.put("preview-fps-range", "30000,30000");
        p.put("preview-fps-range-values", "(30000,30000)");
        p.put("picture-size", size);
        p.put("picture-size-values", all);
        p.put("picture-format", "jpeg");
        p.put("picture-format-values", "jpeg");
        p.put("jpeg-quality", "90");
        p.put("jpeg-thumbnail-size-values", "160x120,0x0");
        p.put("jpeg-thumbnail-width", "160");
        p.put("jpeg-thumbnail-height", "120");
        p.put("jpeg-thumbnail-quality", "90");
        p.put("video-size", size);
        p.put("video-size-values", all);
        p.put("preferred-preview-size-for-video", size);
        if (s.device.autofocus) {
            // The driver focuses automatically (CameraAutoFocus runs it); "auto" focuses
            // on autoFocus(), as Android's default.
            p.put("focus-mode", "auto");
            p.put("focus-mode-values", "auto,continuous-video,continuous-picture");
        } else {
            p.put("focus-mode", "fixed");
            p.put("focus-mode-values", "fixed");
        }
        p.put("focal-length", "4.0");
        p.put("focus-distances", "Infinity,Infinity,Infinity");
        p.put("horizontal-view-angle", "60");
        p.put("vertical-view-angle", "45");
        p.put("whitebalance", "auto");
        p.put("whitebalance-values", "auto");
        p.put("antibanding", "auto");
        p.put("antibanding-values", "auto");
        p.put("effect", "none");
        p.put("effect-values", "none");
        p.put("scene-mode", "auto");
        p.put("scene-mode-values", "auto");
        p.put("exposure-compensation", "0");
        p.put("max-exposure-compensation", "0");
        p.put("min-exposure-compensation", "0");
        p.put("exposure-compensation-step", "0");
        p.put("auto-exposure-lock-supported", "false");
        p.put("auto-whitebalance-lock-supported", "false");
        p.put("zoom-supported", "false");
        p.put("smooth-zoom-supported", "false");
        p.put("max-num-focus-areas", "0");
        p.put("max-num-metering-areas", "0");
        p.put("max-num-detected-faces-hw", "0");
        p.put("max-num-detected-faces-sw", "0");
        p.put("video-stabilization-supported", "false");
        p.put("video-snapshot-supported", "false");
        p.put("recording-hint", "false");
    }

    /** native_setup: 0, or -ENODEV / -EACCES (Camera's constructor throws). */
    public static int setup(Camera camera, Object weakThis, int id) {
        List<WindowsCamera.Device> d = devices();
        if (id < 0 || id >= d.size()) return -ENODEV;
        String pkg = ActivityThread.currentPackageName();
        if (!CameraService.hasCameraPermission(pkg)) {
            log(pkg + " does not have android.permission.CAMERA");
            return -EACCES;
        }
        Session s = new Session(weakThis, d.get(id));
        defaults(s);
        Application application = ActivityThread.currentApplication();
        long identity = Binder.clearCallingIdentity();
        try {
            s.access = CameraService.newCameraAccess(pkg,
                    application == null ? null : application.getAttributionTag());
            synchronized (s.access) {
                s.access.watch();
                s.access.onRevoked = () -> retire(s, true);
                // Weak session keys can be cleared before Camera.finalize() calls
                // native_release. The camera itself is never retained by this action.
                if (camera != null) s.cleanup = Cleanup.CLEANER.register(camera, () -> retire(s, false));
                synchronized (sSessions) {
                    sSessions.put(camera, s);
                }
            }
        } catch (RemoteException | RuntimeException e) {
            if (s.access != null) s.access.close();
            log("camera policy denied " + pkg + ": " + e);
            return -EACCES;
        } catch (Error e) {
            if (s.access != null) s.access.close();
            throw e;
        } finally {
            Binder.restoreCallingIdentity(identity);
        }
        log("open " + id + " (" + s.device.name + ") for " + pkg);
        return 0;
    }

    public static void release(Camera camera) {
        Session s;
        synchronized (sSessions) {
            s = sSessions.remove(camera);
        }
        if (s == null) return;
        if (s.cleanup != null) s.cleanup.clean();
        else retire(s, false);
    }

    private static void retire(Session s, boolean disabled) {
        WindowsCamera.Capture picture;
        synchronized (s) {
            if (s.retired) return;
            s.retired = true;
            picture = s.picture;
        }
        try {
            try {
                if (picture != null) picture.close();
            } finally {
                stop(s, !disabled);
            }
        } finally {
            awaitOpens(s);
            s.access.close();
            if (disabled) post(s, MSG_ERROR, Camera.CAMERA_ERROR_DISABLED, 0, null);
        }
    }

    /**
     * A device open cannot be cancelled inside Media Foundation. Wait, at most 5 s, for opens
     * in flight; each sees the retirement and closes its device before it finishes. Past the
     * bound (a hung driver) the retirement proceeds and is logged; the late open still closes
     * its device when it returns, but after camera access was finished.
     */
    private static void awaitOpens(Session s) {
        synchronized (s) {
            long deadline = android.os.SystemClock.uptimeMillis() + 5_000;
            while (s.opening > 0) {
                long left = deadline - android.os.SystemClock.uptimeMillis();
                if (left <= 0) {
                    log("retire: a device open did not finish in time");
                    return;
                }
                try {
                    s.wait(left);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return;
                }
            }
        }
    }

    // --- parameters -----------------------------------------------------------------------

    public static String getParameters(Camera camera) {
        Session s = session(camera, "getParameters failed (empty parameters)");
        StringBuilder b = new StringBuilder();
        synchronized (s) {
            for (Map.Entry<String, String> e : s.params.entrySet()) {
                if (b.length() > 0) b.append(';');
                b.append(e.getKey()).append('=').append(e.getValue());
            }
        }
        return b.toString();
    }

    public static void setParameters(Camera camera, String flattened) {
        Session s = session(camera, "setParameters failed");
        Map<String, String> p = new LinkedHashMap<>();
        for (String kv : flattened.split(";")) {
            int eq = kv.indexOf('=');
            if (eq > 0) p.put(kv.substring(0, eq), kv.substring(eq + 1));
        }
        String all = sizes(s.device.sizes);
        for (String key : new String[] {"preview-size", "picture-size", "video-size"}) {
            String v = p.get(key);
            if (v != null && !("," + all + ",").contains("," + v + ",")) {
                throw new RuntimeException("setParameters failed");
            }
        }
        String format = p.get("preview-format");
        if (format != null && !format.equals("yuv420sp") && !format.equals("yuv420p")) {
            throw new RuntimeException("setParameters failed");
        }
        String focus = p.get("focus-mode");
        if (focus != null) {
            String supported;
            synchronized (s) {
                supported = s.params.get("focus-mode-values");
            }
            // As the HAL: a mode the camera does not offer (infinity on an autofocus
            // camera, auto on a fixed-focus one) is rejected, not run as another mode.
            if (supported == null || !("," + supported + ",").contains("," + focus + ",")) {
                throw new RuntimeException("setParameters failed");
            }
        }
        synchronized (s) {
            s.params.putAll(p);
        }
    }

    private static Size size(Session s, String key) {
        String v;
        synchronized (s) {
            v = s.params.get(key);
        }
        int x = v != null ? v.indexOf('x') : -1;
        if (x <= 0) return s.device.sizes.get(0);
        return new Size(Integer.parseInt(v.substring(0, x)), Integer.parseInt(v.substring(x + 1)));
    }

    private static int intParam(Session s, String key, int fallback) {
        try {
            synchronized (s) {
                return Integer.parseInt(s.params.get(key));
            }
        } catch (RuntimeException e) {
            return fallback;
        }
    }

    // --- preview ------------------------------------------------------------------------

    public static void setPreviewSurface(Camera camera, Surface surface) throws java.io.IOException {
        Session s = opened(camera);
        if (s == null) throw new java.io.IOException("setPreviewDisplay failed");
        synchronized (s) {
            releaseTextureSurface(s);
            s.previewSurface = surface;
        }
    }

    // Surfaces track (ADR 0056): a SurfaceTexture's producer Surface takes the frames, as
    // setPreviewDisplay's does (a TextureView shows them).
    public static void setPreviewTexture(Camera camera, Object surfaceTexture) throws java.io.IOException {
        Session s = opened(camera);
        if (s == null) throw new java.io.IOException("setPreviewTexture failed");
        synchronized (s) {
            releaseTextureSurface(s);
            if (surfaceTexture instanceof android.graphics.SurfaceTexture) {
                s.textureSurface = new Surface((android.graphics.SurfaceTexture) surfaceTexture);
                s.previewSurface = s.textureSurface;
            } else {
                s.previewSurface = null;
            }
        }
    }

    // With the session's lock held.
    private static void releaseTextureSurface(Session s) {
        if (s.textureSurface != null) {
            if (s.previewSurface == s.textureSurface) s.previewSurface = null;
            s.textureSurface.release();
            s.textureSurface = null;
        }
    }

    public static void setHasPreviewCallback(Camera camera, boolean installed, boolean manual) {
        Session s = opened(camera);
        if (s == null) return;  // nothing to deliver to after a disconnect
        synchronized (s) {
            if (s.callback != installed || s.manualBuffers != manual) ++s.callbackGeneration;
            s.callback = installed;
            s.manualBuffers = manual;
            s.frameInFlight = false;
            if (!installed || !manual) s.buffers.clear();
        }
    }

    public static void addCallbackBuffer(Camera camera, byte[] buffer, int msgType) {
        Session s = opened(camera);
        if (s == null) return;  // no more frames after a disconnect
        if (msgType != MSG_PREVIEW_FRAME || buffer == null) return;  // no raw images
        synchronized (s) {
            s.buffers.add(buffer);
        }
    }

    public static boolean previewEnabled(Camera camera) {
        Session s = opened(camera);
        return s != null && s.previewing;
    }

    private static WindowsCamera.Capture open(Session s, Size size, CameraImageSource.Choice choice) {
        try {
            return CameraImageSource.open(s.device.id, size.getWidth(), size.getHeight(),
                    choice);
        } catch (WindowsCamera.OpenException e) {
            log(e.getMessage());
            return null;
        }
    }

    public static void startPreview(Camera camera) {
        Session s = session(camera, "startPreview failed");
        Size size;
        long generation;
        CameraImageSource.Choice choice;
        WindowsCamera.Capture previousCapture;
        Thread previousPreview;
        synchronized (s) {
            if (s.openingPreview || (s.previewing && !s.sourceChoice.image())) return;
            size = size(s, "preview-size");
            if (!beginSource(s)) throw new RuntimeException("startPreview failed");
            s.openingPreview = true;
            s.opening++;
            generation = ++s.previewGeneration;
            // Scanners can start the next side without releasing the Camera, or even
            // stopping its preview. Retire the old image before asking so it cannot be
            // scanned as the next side while the user is still choosing. A still capture
            // keeps its own Choice; reopening it at picture-size must keep that image.
            if (s.sourceChoice.image()) s.sourceChoice = new CameraImageSource.Choice();
            choice = s.sourceChoice;
            previousCapture = s.capture;
            previousPreview = s.preview;
            clearPreview(s);
        }
        WindowsCamera.Capture capture = null;
        boolean started = false;
        try {
            closePreview(previousCapture, previousPreview, true);
            synchronized (s) {
                if (s.retired || generation != s.previewGeneration) {
                    throw new RuntimeException("startPreview failed");
                }
            }
            // The Windows question waits for the user outside the session's lock.
            if (CameraImageSource.decide(s.device.id, choice,
                    size.getWidth(), size.getHeight()).kind
                    == CameraImageSource.Selection.CANCELLED) {
                choice.resetCancelled();
                throw new RuntimeException("startPreview failed");
            }
            synchronized (s) {
                if (s.retired || generation != s.previewGeneration) {
                    throw new RuntimeException("startPreview failed");
                }
            }
            capture = open(s, size, choice);
            synchronized (s) {
                if (capture == null || s.retired || generation != s.previewGeneration) {
                    throw new RuntimeException("startPreview failed");
                }
                WindowsCamera.Capture current = capture;
                Thread preview = new Thread(() -> runPreview(s, current, size), "legacy-camera-preview");
                preview.setDaemon(true);
                s.capture = capture;
                s.preview = preview;
                s.previewing = true;
                try {
                    preview.start();
                    started = true;
                } finally {
                    if (!started) clearPreview(s);
                }
            }
        } finally {
            try {
                if (!started && capture != null) capture.close();
            } finally {
                synchronized (s) {
                    s.openingPreview = false;
                    s.opening--;
                    s.notifyAll();
                    if (!started) finishSource(s);
                }
            }
        }
        log("preview started at " + size);
    }

    private static void runPreview(Session s, WindowsCamera.Capture capture, Size size) {
        try {
            previewLoop(s, capture, size);
        } finally {
            try {
                capture.close();
            } finally {
                synchronized (s) {
                    if (s.capture == capture) clearPreview(s);
                    finishSource(s);
                }
            }
        }
    }

    // Both preview and still capture may own the source while transitioning.
    // The AppOps token stays active until the last of their resources is retired.
    private static boolean beginSource(Session s) {
        if (s.retired || !s.access.startCapture()) return false;
        ++s.sourceUsers;
        return true;
    }

    private static void finishSource(Session s) {
        if (--s.sourceUsers == 0) s.access.finishCapture();
    }

    /** The Camera2 AF mode of a legacy focus mode (OFF: no autofocus). */
    static int afMode(String focusMode) {
        if ("auto".equals(focusMode)) {
            return android.hardware.camera2.CameraMetadata.CONTROL_AF_MODE_AUTO;
        } else if ("continuous-picture".equals(focusMode)) {
            return android.hardware.camera2.CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        } else if ("continuous-video".equals(focusMode)) {
            return android.hardware.camera2.CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_VIDEO;
        }
        return android.hardware.camera2.CameraMetadata.CONTROL_AF_MODE_OFF;
    }

    /** One preview frame through the AF state machine; answers a pending autoFocus. */
    private static void focusFrame(Session s, CameraAutoFocus af, WindowsCamera.Capture capture,
            byte[] nv12) {
        int trigger;
        int mode;
        synchronized (s) {
            trigger = s.afTrigger;
            s.afTrigger = AF_TRIGGER_IDLE;
            mode = afMode(s.params.get("focus-mode"));
            // Only a scan started for the pending call may answer it: a lock left by an
            // earlier scan must not, while this call's START waits for the next frame.
            if (trigger == AF_TRIGGER_START) s.focusStarted = s.focusRequest;
        }
        int state = af.frame(mode, trigger, android.os.SystemClock.uptimeMillis(),
                CameraAutoFocus.sharpness(nv12, capture.width, capture.height));
        boolean locked = state == android.hardware.camera2.CameraMetadata
                .CONTROL_AF_STATE_FOCUSED_LOCKED
                || state == android.hardware.camera2.CameraMetadata
                        .CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
        synchronized (s) {
            if (s.retired || !s.previewing || s.capture != capture) return;
            s.focusLocked = locked;
            if (s.focusPending && locked && s.afTrigger != AF_TRIGGER_CANCEL
                    && s.focusStarted == s.focusRequest) {
                s.focusPending = false;
                boolean focused = state == android.hardware.camera2.CameraMetadata
                        .CONTROL_AF_STATE_FOCUSED_LOCKED;
                log("autoFocus: " + (focused ? "focused" : "not focused") + ", lens locked");
                post(s, MSG_FOCUS, focused ? 1 : 0, 0, null);
            }
        }
    }

    private static void previewLoop(Session s, WindowsCamera.Capture capture, Size size) {
        byte[] nv12 = new byte[capture.width * capture.height * 3 / 2];
        boolean surfaceFailed = false;
        CameraAutoFocus af = s.device.autofocus && !capture.isFrame()
                ? new CameraAutoFocus(CameraAutoFocus.lensOf(capture, "legacy " + s.device.name))
                : null;
        while (true) {
            synchronized (s) {
                if (s.retired || !s.previewing || s.capture != capture) break;
            }
            int hr = capture.read(nv12);
            synchronized (s) {
                // A blocked read can outlive stop's bounded join and a restart.
                // Its old capture must not publish into the replacement preview.
                if (s.retired || !s.previewing || s.capture != capture) break;
                if (hr != 0) post(s, MSG_ERROR, 1 /* CAMERA_ERROR_UNKNOWN */, 0, null);
            }
            if (hr != 0) {
                log(String.format("reading a frame: 0x%08x", hr));
                break;
            }
            if (af != null) focusFrame(s, af, capture, nv12);
            int w = size.getWidth();
            int h = size.getHeight();
            Surface surface;
            boolean callback;
            boolean manual;
            boolean inFlight;
            long callbackGeneration;
            synchronized (s) {
                if (s.retired || !s.previewing || s.capture != capture) break;
                surface = s.previewSurface;
                callback = s.callback;
                manual = s.manualBuffers;
                inFlight = s.frameInFlight;
                callbackGeneration = s.callbackGeneration;
            }
            if (surface != null) {
                int r = CameraFrames.deliver(surface, nv12, capture.width, capture.height,
                        System.nanoTime(), null);
                if (r != CameraFrames.OK) {
                    if (!surfaceFailed) {
                        surfaceFailed = true;
                        log("the preview surface takes no frames (no native window)");
                    }
                } else {
                    surfaceFailed = false;
                }
            }
            synchronized (s) {
                // Native surface delivery can also outlive the bounded stop join.
                if (s.retired || !s.previewing || s.capture != capture) break;
            }
            if (callback && (manual || !inFlight)) {
                byte[] frame = frame(s, nv12, capture.width, capture.height, w, h, manual,
                        capture, callbackGeneration);
                if (frame != null) {
                    synchronized (s) {
                        if (s.retired || !s.previewing || s.capture != capture) break;
                        if (!s.callback || s.callbackGeneration != callbackGeneration) continue;
                        // Camera.postEventFromNative only enqueues a Handler message;
                        // keep admission atomic with stop/restart, never conversion.
                        post(s, MSG_PREVIEW_FRAME, 0, 0, frame);
                    }
                }
            }
        }
    }

    /** A preview frame in the preview format: NV21 (yuv420sp) or YV12 (yuv420p). */
    private static byte[] frame(Session s, byte[] nv12, int cw, int ch, int w, int h,
            boolean manual, WindowsCamera.Capture capture, long callbackGeneration) {
        String format;
        byte[] buffer;
        synchronized (s) {
            // Recheck while reserving a buffer, including a restart immediately
            // after the post-delivery check above.
            if (s.retired || !s.previewing || s.capture != capture) return null;
            if (!s.callback || s.callbackGeneration != callbackGeneration) return null;
            format = s.params.get("preview-format");
            buffer = manual ? s.buffers.poll() : null;
        }
        // YV12: Y (stride aligned to 16), then V, then U (strides aligned to 16).
        int yStride = (w + 15) / 16 * 16;
        int cStride = (yStride / 2 + 15) / 16 * 16;
        int ch2 = h / 2;
        boolean planar = "yuv420p".equals(format);
        int required = planar ? yStride * h + 2 * cStride * ch2 : w * h * 3 / 2;
        // An absent/undersized caller buffer drops the frame, including conversion.
        // Surface delivery above remains independent of callback-buffer availability.
        if (manual && (buffer == null || buffer.length < required)) return null;
        byte[] nv21 = CameraFrames.nv21(nv12, cw, ch, w, h);
        if (!planar) {
            if (!manual) return nv21;
            System.arraycopy(nv21, 0, buffer, 0, required);
            return buffer;
        }
        byte[] out = manual ? buffer : new byte[required];
        // Clear only padding in a reused buffer, preserving bytes beyond the frame.
        for (int y = 0; y < h; y++) {
            System.arraycopy(nv21, y * w, out, y * yStride, w);
            if (manual) Arrays.fill(out, y * yStride + w, (y + 1) * yStride, (byte) 0);
        }
        int vAt = yStride * h;
        int uAt = vAt + cStride * ch2;
        for (int y = 0; y < ch2; y++) {
            for (int x = 0; x < w / 2; x++) {
                int at = w * h + y * w + x * 2;
                out[vAt + y * cStride + x] = nv21[at];
                out[uAt + y * cStride + x] = nv21[at + 1];
            }
            if (manual) {
                Arrays.fill(out, vAt + y * cStride + w / 2, vAt + (y + 1) * cStride, (byte) 0);
                Arrays.fill(out, uAt + y * cStride + w / 2, uAt + (y + 1) * cStride, (byte) 0);
            }
        }
        return out;
    }

    public static void stopPreview(Camera camera) {
        // Disconnecting already stopped the preview; stopping it again does nothing.
        Session s = opened(camera);
        if (s != null) stop(s);
    }

    private static void stop(Session s) {
        stop(s, true);
    }

    private static void stop(Session s, boolean waitForPreview) {
        Thread t;
        WindowsCamera.Capture capture;
        synchronized (s) {
            ++s.previewGeneration;
            t = s.preview;
            capture = s.capture;
            clearPreview(s);
        }
        closePreview(capture, t, waitForPreview);
    }

    private static void closePreview(WindowsCamera.Capture capture, Thread t, boolean waitForPreview) {
        if (capture == null) return;
        // A blocked read retains its native handle and closes it on exit. Closing
        // here immediately prevents a new read, including during policy revocation.
        capture.close();
        if (waitForPreview && t != null && t != Thread.currentThread()) {
            try {
                t.join(3000);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
        log("preview stopped");
    }

    private static void clearPreview(Session s) {
        s.previewing = false;
        s.frameInFlight = false;
        s.focusPending = false;
        s.afTrigger = AF_TRIGGER_IDLE;
        s.preview = null;
        s.capture = null;
    }

    // --- pictures -------------------------------------------------------------------------

    public static void autoFocus(Camera camera) {
        Session s = session(camera, "autoFocus failed");
        synchronized (s) {
            // A selected image has nothing to focus: success at once, as for fixed focus.
            if (s.device.autofocus && !s.sourceChoice.image() && CameraAutoFocus.isAutofocusMode(
                    afMode(s.params.get("focus-mode")))) {
                // The preview's frames run the scan (Android: only while previewing).
                if (!s.previewing) throw new RuntimeException("autoFocus failed");
                s.afTrigger = AF_TRIGGER_START;
                s.focusPending = true;
                s.focusRequest++;
                return;
            }
        }
        // No autofocus in this mode: success at once, as Android documents for fixed focus.
        postWhileOpen(s, MSG_FOCUS, 1 /* success */, null);
    }

    public static void cancelAutoFocus(Camera camera) {
        Session s = session(camera, "cancelAutoFocus failed");
        synchronized (s) {
            s.focusPending = false;
            if (s.device.autofocus) s.afTrigger = AF_TRIGGER_CANCEL;
        }
    }

    public static void takePicture(Camera camera, int msgType) {
        Session s = session(camera, "takePicture failed");
        Size picture = size(s, "picture-size");
        int quality = intParam(s, "jpeg-quality", 90);
        synchronized (s) {
            if (!s.previewing || s.takingPicture || !beginSource(s)) {
                throw new RuntimeException("takePicture failed");
            }
            s.takingPicture = true;
            try {
                CameraImageSource.Choice choice = s.sourceChoice;
                Thread t = new Thread(() -> capturePicture(s, picture, quality, msgType, choice),
                        "legacy-camera-picture");
                t.setDaemon(true);
                t.start();
            } catch (RuntimeException | Error failure) {
                s.takingPicture = false;
                finishSource(s);
                throw failure;
            }
        }
    }

    private static void capturePicture(Session s, Size picture, int quality, int msgType,
            CameraImageSource.Choice choice) {
        try {
            boolean keepFocus;
            synchronized (s) {
                keepFocus = s.device.autofocus && s.focusLocked;
            }
            stop(s);
            synchronized (s) {
                if (s.retired) return;
                s.opening++;
            }
            try {
            try (WindowsCamera.Capture c = open(s, picture, choice)) {
                if (c == null) {
                    postWhileOpen(s, MSG_ERROR, 1, null);
                    return;
                }
                synchronized (s) {
                    if (s.retired) return;
                    s.picture = c;
                }
                // A locked focus stays locked for the picture's capture.
                if (keepFocus) c.focus(WindowsCamera.Capture.FOCUS_LOCK, null);
                byte[] nv12 = new byte[c.width * c.height * 3 / 2];
                if (c.read(nv12) != 0) {
                    postWhileOpen(s, MSG_ERROR, 1, null);
                    return;
                }
                if (s.retired) return;
                if ((msgType & MSG_SHUTTER) != 0) postWhileOpen(s, MSG_SHUTTER, 0, null);
                if ((msgType & MSG_RAW_IMAGE) != 0) postWhileOpen(s, MSG_RAW_IMAGE, 0, null);
                if ((msgType & MSG_POSTVIEW_FRAME) != 0) {
                    postWhileOpen(s, MSG_POSTVIEW_FRAME, 0,
                            CameraFrames.nv21(nv12, c.width, c.height, c.width, c.height));
                }
                if ((msgType & MSG_COMPRESSED_IMAGE) != 0) {
                    byte[] jpeg = CameraFrames.jpeg(nv12, c.width, c.height, picture.getWidth(),
                            picture.getHeight(), quality);
                    postWhileOpen(s, MSG_COMPRESSED_IMAGE, 0, jpeg);
                }
            }
            } finally {
                // The still's device is closed (try-with-resources) before retire may proceed.
                synchronized (s) {
                    s.opening--;
                    s.notifyAll();
                }
            }
        } finally {
            synchronized (s) {
                s.picture = null;
                s.takingPicture = false;
                finishSource(s);
            }
        }
    }

    private static void postWhileOpen(Session s, int message, int arg1, Object value) {
        synchronized (s) {
            if (!s.retired) post(s, message, arg1, 0, value);
        }
    }

    // --- what a fixed-focus camera without zoom or face detection answers --------------------

    public static void startSmoothZoom(Camera camera, int value) {
        opened(camera);
        throw new RuntimeException("start smooth zoom failed");
    }

    public static void startFaceDetection(Camera camera, int type) {
        opened(camera);
        throw new RuntimeException("start face detection failed");
    }

    // Commands Android's JNI sends to the camera service (sendCommand); an open camera has
    // nothing to do for them, a disconnected one fails them as the service does.

    public static void setDisplayOrientation(Camera camera, int degrees) {
        session(camera, "set display orientation failed");
    }

    public static void stopSmoothZoom(Camera camera) {
        session(camera, "stop smooth zoom failed");
    }

    public static void stopFaceDetection(Camera camera) {
        session(camera, "stop face detection failed");
    }

    public static void enableFocusMoveCallback(Camera camera, int enable) {
        session(camera, "enable focus move callback failed");
    }

    public static void setPreviewCallbackSurface(Camera camera, Surface surface) throws java.io.IOException {
        if (opened(camera) == null) throw new java.io.IOException("setPreviewCallbackTarget failed");
    }

    /**
     * Camera._enableShutterSound: true while open (the shutter sound is the app's to play
     * here); false once disconnected. Android's JNI may also throw for a service error other
     * than PERMISSION_DENIED; Gesher reports the refusal as false.
     */
    public static boolean enableShutterSound(Camera camera, boolean enabled) {
        return opened(camera) != null;
    }

    public static void setAudioRestriction(Camera camera, int mode) {
        Session s = session(camera);
        synchronized (s) {
            s.audioRestriction = mode;
        }
    }

    public static int getAudioRestriction(Camera camera) {
        Session s = session(camera);
        synchronized (s) {
            return s.audioRestriction;
        }
    }

    /** Camera.lock(): nothing to lock in one process; fails once disconnected, as Android's. */
    public static void lock(Camera camera) {
        session(camera, "lock failed");
    }

    /** Camera.unlock(): fails once disconnected, as Android's. */
    public static void unlock(Camera camera) {
        session(camera, "unlock failed");
    }

    /** Camera.reconnect(): fails with IOException once disconnected, as Android's. */
    public static void reconnect(Camera camera) throws java.io.IOException {
        if (opened(camera) == null) throw new java.io.IOException("reconnect failed");
    }

}
