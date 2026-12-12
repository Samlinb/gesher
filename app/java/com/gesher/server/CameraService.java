/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.Manifest;
import android.app.ActivityThread;
import android.app.AppOpsManager;
import android.app.GesherActivityWindow;
import android.app.WindowConfiguration;
import android.content.AttributionSourceState;
import android.content.Context;
import android.content.pm.IPackageManager;
import android.content.pm.PackageManager;
import android.content.res.CameraCompatibilityInfo;
import android.graphics.Rect;
import android.hardware.CameraStatus;
import android.hardware.ICameraService;
import android.hardware.ICameraServiceListener;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.ICameraDeviceCallbacks;
import android.hardware.camera2.ICameraDeviceUser;
import android.hardware.camera2.impl.CameraMetadataNative;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfiguration;
import android.hardware.camera2.params.StreamConfigurationDuration;
import android.hardware.camera2.utils.CameraIdAndSessionConfiguration;
import android.hardware.camera2.utils.ConcurrentCameraIdCombination;
import android.hardware.display.DisplayManagerGlobal;
import android.os.Binder;
import android.os.IBinder;
import android.os.Process;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.os.ServiceSpecificException;
import android.os.UserHandle;
import android.util.Range;
import android.util.Rational;
import android.util.Size;
import android.util.SizeF;
import android.view.Display;
import android.view.DisplayInfo;
import android.view.Surface;

import com.android.internal.app.IAppOpsCallback;
import com.android.internal.app.IAppOpsService;

import java.lang.reflect.Field;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.LinkedHashSet;
import java.util.Set;
import java.util.TreeSet;

/**
 * {@code media.camera}: cameraserver's ICameraService on Windows (docs/devices.md, ADR
 * 0043), over {@link WindowsCamera}'s devices (Media Foundation's, and GESHER_CAMERA_TEST's
 * test camera). It runs in the app's own process: a capture request's Surfaces are this
 * process's objects (Gesher's ImageReader natives, or native windows), which no binder
 * transaction could carry. Camera ids are "0", "1"... in Windows' order.
 *
 * <p>Characteristics describe an EXTERNAL-level camera (as Android's USB cameras): fixed
 * focus, or for a camera whose driver really focuses automatically
 * ({@link WindowsCamera.Device#autofocus}) the AF modes {@link CameraAutoFocus} runs; auto
 * exposure and white balance only, outputs YUV_420_888, JPEG and PRIVATE at the
 * device's sizes, each at the fastest frame rate Windows offers at that size (its minimum
 * frame duration), and the AE target FPS range up to the device's fastest rate. Sessions
 * admit at most {@link #MAX_PROCESSED_STREAMS} processed outputs and
 * {@link #MAX_STALLING_STREAMS} JPEG output (REQUEST_MAX_NUM_OUTPUT_STREAMS), which covers
 * every mandatory stream combination of an EXTERNAL camera; frames are scaled for a
 * flexible consumer of another size. No physical cameras (not a logical multi-camera).
 * Opening needs a current CAMERA grant for the actual application UID. The protected
 * Windows broker also checks AppOps. No torch, no reprocessing, no offline sessions, no
 * extensions.
 */
public final class CameraService extends ICameraService.Default {
    static final String TAG = "camera";
    static final String SERVICE = "media.camera";

    // HAL pixel formats (system/graphics.h), as the metadata names them.
    static final int HAL_BLOB = 0x21;
    static final int HAL_PRIVATE = 0x22;
    static final int HAL_YCBCR_420_888 = 0x23;
    private static final int[] OUTPUT_FORMATS = {HAL_YCBCR_420_888, HAL_PRIVATE, HAL_BLOB};
    static final long FRAME_DURATION_NS = 33_333_333L;
    /** REQUEST_MAX_NUM_OUTPUT_STREAMS: raw, processed (non-stalling) and stalling (JPEG). */
    static final int MAX_PROCESSED_STREAMS = 3, MAX_STALLING_STREAMS = 1;

    private static volatile CameraService sInstance;

    private volatile List<WindowsCamera.Device> mDevices;
    private final Map<String, OpenCamera> mOpen = new HashMap<>();

    private CameraService() {
    }

    /**
     * The devices, found on first use (not when the process starts), and last the selected-
     * image camera while the Control Center's image-picker setting is on
     * ({@link CameraImageSource}; the setting is followed as it changes).
     */
    List<WindowsCamera.Device> devices() {
        List<WindowsCamera.Device> devices = mDevices;
        if (devices == null) {
            synchronized (this) {
                if (mDevices == null) {
                    mDevices = WindowsCamera.devices();
                    log(WindowsCamera.status() + "; camera ids " + ids(mDevices));
                }
                devices = mDevices;
            }
        }
        return CameraImageSource.withPicker(devices, CameraImageSource.enabled());
    }

    static void log(String message) {
        System.out.println(TAG + ": " + message);
        System.out.flush();
    }

    /** This process's camera service (created on first use). */
    public static synchronized CameraService get() {
        if (sInstance == null) sInstance = new CameraService();
        return sInstance;
    }

    /**
     * Puts {@code media.camera} into this process's ServiceManager cache, where
     * CameraManager looks first (the app process of the Gesher device, and the
     * single-process mode after its services are installed).
     */
    public static void installInProcess() {
        try {
            IBinder binder = StandIn.of(ICameraService.class, get()).asBinder();
            Field f = ServiceManager.class.getDeclaredField("sCache");
            f.setAccessible(true);
            @SuppressWarnings("unchecked")
            Map<String, IBinder> cache = (Map<String, IBinder>) f.get(null);
            synchronized (cache) {
                cache.put(SERVICE, binder);
            }
        } catch (ReflectiveOperationException | RuntimeException e) {
            log("no camera service in this process: " + e);
        }
    }

    private static List<String> ids(List<WindowsCamera.Device> devices) {
        List<String> ids = new ArrayList<>();
        for (int i = 0; i < devices.size(); i++) ids.add(Integer.toString(i));
        return ids;
    }

    WindowsCamera.Device device(String cameraId) {
        try {
            int i = Integer.parseInt(cameraId);
            List<WindowsCamera.Device> devices = devices();
            if (i >= 0 && i < devices.size()) return devices.get(i);
        } catch (NumberFormatException e) {
            // not ours
        }
        throw new ServiceSpecificException(ERROR_ILLEGAL_ARGUMENT,
                "no camera device with id " + cameraId);
    }

    /**
     * Flat {@code [width0, height0, ...]} output sizes of {@code cameraId} for
     * {@code android.media.CamcorderProfile} (compat/media/jni/camcorder_profile_jni.cc),
     * or {@code null} when no camera has that id. The image picker ({@link
     * CameraImageSource#DEVICE_ID}) offers a selected still image in place of a capture,
     * not video recording, so it has no camcorder profiles.
     */
    public static int[] camcorderProfileSizes(int cameraId) {
        if (cameraId < 0) return null;
        List<WindowsCamera.Device> devices = get().devices();
        if (cameraId >= devices.size()) return null;
        WindowsCamera.Device device = devices.get(cameraId);
        if (CameraImageSource.DEVICE_ID.equals(device.id)) return null;
        List<Size> sizes = device.sizes;
        int[] out = new int[sizes.size() * 2];
        for (int i = 0; i < sizes.size(); i++) {
            Size s = sizes.get(i);
            out[i * 2] = s.getWidth();
            out[i * 2 + 1] = s.getHeight();
        }
        return out;
    }

    /**
     * For each of {@link #camcorderProfileSizes}' sizes, the whole frame rate the camera
     * really delivers at it ({@link #wholeFps}): CamcorderProfile's videoFrameRate for a
     * profile at that size (compat/media/camcorder_profile.cc). {@code null} as
     * {@link #camcorderProfileSizes}.
     */
    public static int[] camcorderProfileFrameRates(int cameraId) {
        if (cameraId < 0) return null;
        List<WindowsCamera.Device> devices = get().devices();
        if (cameraId >= devices.size()) return null;
        WindowsCamera.Device device = devices.get(cameraId);
        if (CameraImageSource.DEVICE_ID.equals(device.id)) return null;
        int[] out = new int[device.sizes.size()];
        for (int i = 0; i < out.length; i++) {
            out[i] = wholeFps(device.minFrameDurationNs(device.sizes.get(i)));
        }
        return out;
    }

    /**
     * The sizes CamcorderProfile resolves its qualities to, as ResolveCamcorderProfile in
     * compat/media/camcorder_profile.cc does: the largest (HIGH) and smallest (LOW), equal
     * areas decided by width; for QUALITY_480P the first of 720x480, 704x480 and 640x480
     * the camera offers; and each other named quality's size the camera offers.
     */
    static List<Size> camcorderProfileSizeList(WindowsCamera.Device d) {
        List<Size> out = new ArrayList<>();
        Size largest = null, smallest = null;
        for (Size s : d.sizes) {
            if (s.getWidth() <= 0 || s.getHeight() <= 0) continue;
            if (largest == null || compareArea(s, largest) > 0) largest = s;
            if (smallest == null || compareArea(s, smallest) < 0) smallest = s;
        }
        if (largest == null) return out;
        out.add(largest);
        if (!out.contains(smallest)) out.add(smallest);
        for (Size s : PROFILE_480P_SIZES) {
            if (d.offers(s)) {
                if (!out.contains(s)) out.add(s);
                break;
            }
        }
        for (Size s : NAMED_PROFILE_SIZES) {
            if (d.offers(s) && !out.contains(s)) out.add(s);
        }
        return out;
    }

    /** By area, then by width (camcorder_profile.cc's LOW/HIGH tie-break). */
    private static int compareArea(Size a, Size b) {
        int c = Long.compare((long) a.getWidth() * a.getHeight(),
                (long) b.getWidth() * b.getHeight());
        return c != 0 ? c : Integer.compare(a.getWidth(), b.getWidth());
    }

    /** QUALITY_480P's candidates, in camcorder_profile.cc's order. */
    private static final List<Size> PROFILE_480P_SIZES = List.of(new Size(720, 480),
            new Size(704, 480), new Size(640, 480));

    /** The sizes of CamcorderProfile's other named qualities (QCIF ... 8KUHD). */
    private static final List<Size> NAMED_PROFILE_SIZES = List.of(new Size(176, 144),
            new Size(352, 288), new Size(1280, 720), new Size(1920, 1080), new Size(320, 240),
            new Size(3840, 2160), new Size(640, 480), new Size(4096, 2160),
            new Size(2560, 1440), new Size(2048, 1080), new Size(7680, 4320));

    // --- the device list -------------------------------------------------------------------

    @Override
    public CameraStatus[] addListener(ICameraServiceListener listener) {
        CameraStatus[] statuses = new CameraStatus[devices().size()];
        for (int i = 0; i < statuses.length; i++) {
            CameraStatus s = new CameraStatus();
            s.cameraId = Integer.toString(i);
            s.status = ICameraServiceListener.STATUS_PRESENT;
            s.unavailablePhysicalCameras = new String[0];
            s.clientPackage = "";
            s.deviceId = 0;
            statuses[i] = s;
        }
        return statuses;
    }

    @Override
    public void removeListener(ICameraServiceListener listener) {
    }

    @Override
    public int getNumberOfCameras(int type, AttributionSourceState clientAttribution,
            int devicePolicy) {
        return devices().size();
    }

    @Override
    public ConcurrentCameraIdCombination[] getConcurrentCameraIds() {
        return new ConcurrentCameraIdCombination[0];
    }

    @Override
    public boolean isConcurrentSessionConfigurationSupported(
            CameraIdAndSessionConfiguration[] sessions, int targetSdkVersion,
            AttributionSourceState clientAttribution, int devicePolicy) {
        return false;
    }

    @Override
    public boolean isHiddenPhysicalCamera(String cameraId) {
        return false;
    }

    @Override
    public android.hardware.camera2.params.VendorTagDescriptor getCameraVendorTagDescriptor() {
        return null;
    }

    @Override
    public android.hardware.camera2.params.VendorTagDescriptorCache getCameraVendorTagCache() {
        return null;
    }

    @Override
    public void notifySystemEvent(int eventId, int[] args) {
    }

    @Override
    public void notifyDisplayConfigurationChange() {
    }

    @Override
    public void notifyDeviceStateChange(long newState) {
    }

    @Override
    public void setTorchMode(String cameraId, boolean enabled, IBinder clientBinder,
            AttributionSourceState clientAttribution, int devicePolicy) {
        throw new ServiceSpecificException(ERROR_ILLEGAL_ARGUMENT,
                "camera " + cameraId + " has no flash unit");
    }

    // --- characteristics -------------------------------------------------------------------

    @Override
    public CameraMetadataNative getCameraCharacteristics(String cameraId, int targetSdkVersion,
            CameraCompatibilityInfo compatInfo, AttributionSourceState clientAttribution,
            int devicePolicy) {
        return characteristics(device(cameraId));
    }

    @Override
    public CameraMetadataNative getSessionCharacteristics(String cameraId, int targetSdkVersion,
            CameraCompatibilityInfo compatInfo, SessionConfiguration sessionConfiguration,
            AttributionSourceState clientAttribution, int devicePolicy) {
        device(cameraId);
        throw new ServiceSpecificException(ERROR_INVALID_OPERATION,
                "session-specific camera characteristics are not supported");
    }

    @Override
    public boolean isSessionConfigurationWithParametersSupported(String cameraId,
            int targetSdkVersion, SessionConfiguration sessionConfiguration,
            AttributionSourceState clientAttribution, int devicePolicy) {
        // This backend implements the connected device's stream query. It does not
        // advertise INFO_SESSION_CONFIGURATION_QUERY_VERSION or validate session parameters.
        device(cameraId);
        throw new ServiceSpecificException(ERROR_INVALID_OPERATION,
                "camera session configuration queries with parameters are not supported");
    }

    @Override
    public CameraMetadataNative createDefaultRequest(String cameraId, int templateId,
            AttributionSourceState clientAttribution, int devicePolicy) {
        return defaultRequest(device(cameraId), templateId);
    }

    static boolean supportsOutputFormat(int format) {
        for (int supported : OUTPUT_FORMATS) {
            if (supported == format) return true;
        }
        return false;
    }

    static CameraMetadataNative characteristics(WindowsCamera.Device d) {
        CameraMetadataNative m = new CameraMetadataNative();
        Size largest = d.sizes.get(0);
        List<StreamConfiguration> configs = new ArrayList<>();
        List<StreamConfigurationDuration> durations = new ArrayList<>();
        List<StreamConfigurationDuration> stalls = new ArrayList<>();
        for (int format : OUTPUT_FORMATS) {
            for (Size s : d.sizes) {
                // Every format is made from the same NV12 frames, which arrive at the
                // fastest rate Windows offers at this size.
                long frame = d.minFrameDurationNs(s);
                configs.add(new StreamConfiguration(format, s.getWidth(), s.getHeight(), false));
                durations.add(new StreamConfigurationDuration(format, s.getWidth(),
                        s.getHeight(), frame));
                stalls.add(new StreamConfigurationDuration(format, s.getWidth(), s.getHeight(),
                        format == HAL_BLOB ? jpegStallNs(s, frame) : 0));
            }
        }
        m.set(CameraCharacteristics.SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
                configs.toArray(new StreamConfiguration[0]));
        m.set(CameraCharacteristics.SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
                durations.toArray(new StreamConfigurationDuration[0]));
        m.set(CameraCharacteristics.SCALER_AVAILABLE_STALL_DURATIONS,
                stalls.toArray(new StreamConfigurationDuration[0]));
        // A PC's camera faces the user unless configured as rear (maintainer decision,
        // CONTRIBUTING.md), as the legacy API reports it.
        m.set(CameraCharacteristics.LENS_FACING, d.isRearFacing() ? CameraMetadata.LENS_FACING_BACK
                : CameraMetadata.LENS_FACING_FRONT);
        m.set(CameraCharacteristics.INFO_SUPPORTED_HARDWARE_LEVEL,
                CameraMetadata.INFO_SUPPORTED_HARDWARE_LEVEL_EXTERNAL);
        m.set(CameraCharacteristics.SENSOR_ORIENTATION,
                sensorOrientation(d.isRearFacing()));
        m.set(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES,
                new int[] {CameraMetadata.REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE});
        m.set(CameraCharacteristics.REQUEST_PARTIAL_RESULT_COUNT, 1);
        m.set(CameraCharacteristics.REQUEST_PIPELINE_MAX_DEPTH, (byte) 4);
        m.set(CameraCharacteristics.REQUEST_MAX_NUM_OUTPUT_STREAMS,
                new int[] {0, MAX_PROCESSED_STREAMS, MAX_STALLING_STREAMS});
        m.set(CameraCharacteristics.REQUEST_MAX_NUM_INPUT_STREAMS, 0);
        m.set(CameraCharacteristics.SYNC_MAX_LATENCY, CameraMetadata.SYNC_MAX_LATENCY_UNKNOWN);
        m.set(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE,
                new Rect(0, 0, largest.getWidth(), largest.getHeight()));
        m.set(CameraCharacteristics.SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE,
                new Rect(0, 0, largest.getWidth(), largest.getHeight()));
        m.set(CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE, largest);
        m.set(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE, new SizeF(3.2f, 2.4f));
        m.set(CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE,
                CameraMetadata.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME);
        m.set(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
                aeTargetFpsRanges(d));
        m.set(CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES,
                new int[] {CameraMetadata.CONTROL_AE_MODE_ON});
        m.set(CameraCharacteristics.CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
                new int[] {CameraMetadata.CONTROL_AE_ANTIBANDING_MODE_AUTO});
        m.set(CameraCharacteristics.CONTROL_AE_COMPENSATION_RANGE, Range.create(0, 0));
        m.set(CameraCharacteristics.CONTROL_AE_COMPENSATION_STEP, new Rational(1, 1));
        m.set(CameraCharacteristics.CONTROL_AE_LOCK_AVAILABLE, false);
        m.set(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES, afModes(d));
        m.set(CameraCharacteristics.CONTROL_AWB_AVAILABLE_MODES,
                new int[] {CameraMetadata.CONTROL_AWB_MODE_AUTO});
        m.set(CameraCharacteristics.CONTROL_AWB_LOCK_AVAILABLE, false);
        m.set(CameraCharacteristics.CONTROL_AVAILABLE_MODES,
                new int[] {CameraMetadata.CONTROL_MODE_AUTO});
        m.set(CameraCharacteristics.CONTROL_AVAILABLE_SCENE_MODES,
                new int[] {CameraMetadata.CONTROL_SCENE_MODE_DISABLED});
        m.set(CameraCharacteristics.CONTROL_AVAILABLE_EFFECTS,
                new int[] {CameraMetadata.CONTROL_EFFECT_MODE_OFF});
        m.set(CameraCharacteristics.CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
                new int[] {CameraMetadata.CONTROL_VIDEO_STABILIZATION_MODE_OFF});
        m.set(CameraCharacteristics.CONTROL_MAX_REGIONS, new int[] {0, 0, 0});
        m.set(CameraCharacteristics.FLASH_INFO_AVAILABLE, false);
        m.set(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS, new float[] {3.5f});
        m.set(CameraCharacteristics.LENS_INFO_AVAILABLE_APERTURES, new float[] {2.0f});
        // 0: fixed focus. A focusing lens needs a nonzero nearest focus; Windows does not
        // report one, and with UNCALIBRATED distances (below) the value is in unspecified
        // units (Android: the largest focus position), so it marks a focusable lens and
        // claims no distance (no LENS_FOCUS_DISTANCE is reported).
        m.set(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE,
                d.autofocus ? NOMINAL_MINIMUM_FOCUS_DIOPTERS : 0f);
        m.set(CameraCharacteristics.LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
                CameraMetadata.LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED);
        m.set(CameraCharacteristics.JPEG_AVAILABLE_THUMBNAIL_SIZES,
                new Size[] {new Size(0, 0)});
        m.set(CameraCharacteristics.SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, 1f);
        m.set(CameraCharacteristics.SCALER_CROPPING_TYPE,
                CameraMetadata.SCALER_CROPPING_TYPE_CENTER_ONLY);
        m.set(CameraCharacteristics.STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
                new int[] {CameraMetadata.STATISTICS_FACE_DETECT_MODE_OFF});
        m.set(CameraCharacteristics.STATISTICS_INFO_MAX_FACE_COUNT, 0);
        m.set(CameraCharacteristics.NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
                new int[] {CameraMetadata.NOISE_REDUCTION_MODE_OFF});
        m.set(CameraCharacteristics.EDGE_AVAILABLE_EDGE_MODES,
                new int[] {CameraMetadata.EDGE_MODE_OFF});
        m.set(CameraCharacteristics.REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, tagsOf(m));
        m.set(CameraCharacteristics.REQUEST_AVAILABLE_REQUEST_KEYS,
                tagsOf(defaultRequest(d, CameraDevice_TEMPLATE_PREVIEW)));
        m.set(CameraCharacteristics.REQUEST_AVAILABLE_RESULT_KEYS,
                tagsOf(CameraDeviceUser.result(defaultRequest(d, CameraDevice_TEMPLATE_PREVIEW),
                        0)));
        m.set(CameraCharacteristics.REQUEST_AVAILABLE_SESSION_KEYS, new int[0]);
        return m;
    }

    /**
     * The fastest whole frame rate (frames a second) the device offers at any size: the
     * shortest of its minimum frame durations, rounded down so a rate is never raised
     * (7.5 gives 7), but within {@link #FPS_TOLERANCE} of the next whole rate counted as it
     * (the NTSC 29.97 and 59.94 are 30 and 60, as Android's cameras report them).
     */
    static int maxFps(WindowsCamera.Device d) {
        long shortest = Long.MAX_VALUE;
        for (Size s : d.sizes) shortest = Math.min(shortest, d.minFrameDurationNs(s));
        return wholeFps(shortest);
    }

    /** How far below a whole rate (frames a second) still counts as it. */
    static final double FPS_TOLERANCE = 0.05;

    /** {@code durationNs} as a whole rate: rounded down, within FPS_TOLERANCE up. */
    static int wholeFps(long durationNs) {
        return (int) Math.max(1, Math.floor(1e9 / durationNs + FPS_TOLERANCE));
    }

    /**
     * The assumed JPEG encode cost per megapixel, an upper bound rather than a measurement:
     * the capture thread scales the NV12 frame to NV21 and encodes it with YuvImage
     * (hwui's libjpeg-turbo) before the next frame, which on a current x86-64 core takes
     * a few milliseconds per megapixel; 25 ms leaves room for slow PCs.
     */
    static final long JPEG_ENCODE_NS_PER_MEGAPIXEL = 25_000_000L;

    /**
     * A JPEG output's stall duration at {@code size}: the frame and its encode on the
     * capture thread, at least the size's frame duration, else the per-megapixel bound.
     */
    static long jpegStallNs(Size size, long frameNs) {
        long pixels = (long) size.getWidth() * size.getHeight();
        long encode = (pixels * JPEG_ENCODE_NS_PER_MEGAPIXEL + 999_999L) / 1_000_000L;
        return Math.max(frameNs, encode);
    }

    /**
     * CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES from the device's real rates: {@code [F/2, F]}
     * and {@code [F, F]} for its fastest rate F, and {@code [x, x]} for each CamcorderProfile
     * videoFrameRate x (the camera's real rate at a profile's size), as Android requires of
     * LEGACY and better cameras. A session runs at the mode of its largest configured
     * stream, as AOSP's external camera HAL configures a webcam, and a request's range
     * selects that size's native type whose rate is the fastest not above the range's
     * maximum (CameraDeviceUser.applyRequestedRate). Each [x, x] is reachable at its
     * profile's size, where x is a native rate; a session of another size reaches x only if
     * that size has a type at or below it (else its slowest rate is used and logged), the
     * same limit as AOSP's external cameras.
     */
    @SuppressWarnings("unchecked")
    static Range<Integer>[] aeTargetFpsRanges(WindowsCamera.Device d) {
        int max = maxFps(d);
        Set<Range<Integer>> ranges = new LinkedHashSet<>();
        ranges.add(Range.create(Math.max(1, max / 2), max));
        ranges.add(Range.create(max, max));
        Set<Integer> profileRates = new TreeSet<>();
        for (Size s : camcorderProfileSizeList(d)) profileRates.add(wholeFps(d.minFrameDurationNs(s)));
        for (int x : profileRates) {
            if (x <= max) ranges.add(Range.create(x, x));
        }
        return ranges.toArray(new Range[0]);
    }

    /** The nominal nearest focus of a focusing PC camera (uncalibrated diopters). */
    static final float NOMINAL_MINIMUM_FOCUS_DIOPTERS = 10f;

    /**
     * The AF modes: OFF alone for fixed focus; for real autofocus the modes
     * {@link CameraAutoFocus} runs over the driver's focus. OFF is not offered then: it would
     * mean manual focus by LENS_FOCUS_DISTANCE, which Windows' uncalibrated lens positions
     * cannot honour.
     */
    static int[] afModes(WindowsCamera.Device d) {
        if (!d.autofocus) return new int[] {CameraMetadata.CONTROL_AF_MODE_OFF};
        return new int[] {CameraMetadata.CONTROL_AF_MODE_AUTO,
                CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_VIDEO,
                CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE};
    }

    /** CameraDevice.TEMPLATE_PREVIEW (ICameraDeviceUser's too). */
    static final int CameraDevice_TEMPLATE_PREVIEW = ICameraDeviceUser.TEMPLATE_PREVIEW;

    /**
     * Sensor orientation in degrees (0, 90, 180, 270), relative to the display rotation of
     * the Activity using the camera (maintainer-approved desktop adaptation, CONTRIBUTING.md).
     * Media Foundation supplies frames upright for the desktop monitor and Gesher does not
     * rotate preview buffers for {@code setDisplayOrientation}, while an Android task may be
     * portrait or landscape. Matching the Activity's own rotation makes Android's standard
     * formulas give 0 (rear: {@code (o - d + 360) % 360}; front, mirrored:
     * {@code (360 - (o + d) % 360) % 360}), so apps keep upright, unswapped preview sizes.
     * Camera2 and the legacy API both pass the camera's own facing (a PC's camera is FRONT
     * unless configured as rear), so the two APIs and CameraX agree.
     * Apps that cache the value (CameraX caches CameraCharacteristics per process) keep the
     * rotation of their first read (docs/devices.md).
     */
    static int sensorOrientation(boolean rearFacing) {
        int degrees = displayDegrees();
        return rearFacing ? degrees : (360 - degrees) % 360;
    }

    /**
     * The calling process's own Activity rotation, which its {@code Display.getRotation()}
     * reports; the system display's (the focused task's) only when the process has no
     * Activity, as in a service.
     */
    private static int displayDegrees() {
        int rotation = WindowConfiguration.ROTATION_UNDEFINED;
        try {
            rotation = GesherActivityWindow.activeDisplayRotation();
        } catch (Throwable ignored) {
        }
        if (rotation == WindowConfiguration.ROTATION_UNDEFINED) {
            try {
                DisplayManagerGlobal dm = DisplayManagerGlobal.getInstance();
                DisplayInfo info = dm != null ? dm.getDisplayInfo(Display.DEFAULT_DISPLAY) : null;
                if (info != null) rotation = info.rotation;
            } catch (Throwable ignored) {
            }
        }
        switch (rotation) {
            case Surface.ROTATION_90:
                return 90;
            case Surface.ROTATION_180:
                return 180;
            case Surface.ROTATION_270:
                return 270;
            default:
                return 0;
        }
    }

    /** The tags of what {@code m} holds, for the available-keys lists. */
    private static int[] tagsOf(CameraMetadataNative m) {
        List<Integer> tags = new ArrayList<>();
        for (Field f : CaptureRequest.class.getFields()) {
            collect(f, m, tags);
        }
        for (Field f : CameraCharacteristics.class.getFields()) {
            collect(f, m, tags);
        }
        for (Field f : android.hardware.camera2.CaptureResult.class.getFields()) {
            collect(f, m, tags);
        }
        int[] result = new int[tags.size()];
        for (int i = 0; i < result.length; i++) result[i] = tags.get(i);
        return result;
    }

    private static void collect(Field f, CameraMetadataNative m, List<Integer> tags) {
        try {
            Object key = f.get(null);
            String name;
            if (key instanceof CaptureRequest.Key) {
                name = ((CaptureRequest.Key<?>) key).getName();
            } else if (key instanceof CameraCharacteristics.Key) {
                name = ((CameraCharacteristics.Key<?>) key).getName();
            } else if (key instanceof android.hardware.camera2.CaptureResult.Key) {
                name = ((android.hardware.camera2.CaptureResult.Key<?>) key).getName();
            } else {
                return;
            }
            int tag = CameraMetadataNative.getTag(name);
            if (!tags.contains(tag) && m.readValues(tag) != null) tags.add(tag);
        } catch (IllegalAccessException | IllegalArgumentException e) {
            // synthetic keys have no tag
        }
    }

    static CameraMetadataNative defaultRequest(WindowsCamera.Device d, int templateId) {
        if (templateId < ICameraDeviceUser.TEMPLATE_PREVIEW
                || templateId > ICameraDeviceUser.TEMPLATE_MANUAL) {
            throw new ServiceSpecificException(ERROR_ILLEGAL_ARGUMENT,
                    "unknown template " + templateId);
        }
        if (templateId == ICameraDeviceUser.TEMPLATE_MANUAL
                || templateId == ICameraDeviceUser.TEMPLATE_ZERO_SHUTTER_LAG) {
            throw new ServiceSpecificException(ERROR_ILLEGAL_ARGUMENT,
                    "template " + templateId + " is not supported by this camera");
        }
        CameraMetadataNative m = new CameraMetadataNative();
        int intent;
        switch (templateId) {
            case ICameraDeviceUser.TEMPLATE_STILL_CAPTURE:
                intent = CameraMetadata.CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
                break;
            case ICameraDeviceUser.TEMPLATE_RECORD:
                intent = CameraMetadata.CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
                break;
            case ICameraDeviceUser.TEMPLATE_VIDEO_SNAPSHOT:
                intent = CameraMetadata.CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
                break;
            default:
                intent = CameraMetadata.CONTROL_CAPTURE_INTENT_PREVIEW;
                break;
        }
        m.set(CaptureRequest.CONTROL_CAPTURE_INTENT, intent);
        m.set(CaptureRequest.CONTROL_MODE, CameraMetadata.CONTROL_MODE_AUTO);
        m.set(CaptureRequest.CONTROL_AE_MODE, CameraMetadata.CONTROL_AE_MODE_ON);
        m.set(CaptureRequest.CONTROL_AE_ANTIBANDING_MODE,
                CameraMetadata.CONTROL_AE_ANTIBANDING_MODE_AUTO);
        m.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, 0);
        m.set(CaptureRequest.CONTROL_AE_LOCK, false);
        // [F/2, F] for preview and stills; the constant [F, F] for video, as Android's
        // recording templates ask for a fixed rate.
        boolean video = intent == CameraMetadata.CONTROL_CAPTURE_INTENT_VIDEO_RECORD
                || intent == CameraMetadata.CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
        m.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, aeTargetFpsRanges(d)[video ? 1 : 0]);
        m.set(CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER,
                CameraMetadata.CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
        int afMode = CameraMetadata.CONTROL_AF_MODE_OFF;
        if (d.autofocus) {
            // As Android's cameras default: continuous focus, the video flavour for video.
            afMode = intent == CameraMetadata.CONTROL_CAPTURE_INTENT_VIDEO_RECORD
                    || intent == CameraMetadata.CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT
                    ? CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_VIDEO
                    : CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        }
        m.set(CaptureRequest.CONTROL_AF_MODE, afMode);
        m.set(CaptureRequest.CONTROL_AF_TRIGGER, CameraMetadata.CONTROL_AF_TRIGGER_IDLE);
        m.set(CaptureRequest.CONTROL_AWB_MODE, CameraMetadata.CONTROL_AWB_MODE_AUTO);
        m.set(CaptureRequest.CONTROL_AWB_LOCK, false);
        m.set(CaptureRequest.CONTROL_EFFECT_MODE, CameraMetadata.CONTROL_EFFECT_MODE_OFF);
        m.set(CaptureRequest.CONTROL_SCENE_MODE, CameraMetadata.CONTROL_SCENE_MODE_DISABLED);
        m.set(CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE,
                CameraMetadata.CONTROL_VIDEO_STABILIZATION_MODE_OFF);
        m.set(CaptureRequest.FLASH_MODE, CameraMetadata.FLASH_MODE_OFF);
        m.set(CaptureRequest.JPEG_QUALITY, (byte) 95);
        m.set(CaptureRequest.JPEG_ORIENTATION, 0);
        m.set(CaptureRequest.JPEG_THUMBNAIL_SIZE, new Size(0, 0));
        m.set(CaptureRequest.LENS_FOCAL_LENGTH, 3.5f);
        m.set(CaptureRequest.LENS_APERTURE, 2.0f);
        m.set(CaptureRequest.NOISE_REDUCTION_MODE, CameraMetadata.NOISE_REDUCTION_MODE_OFF);
        m.set(CaptureRequest.EDGE_MODE, CameraMetadata.EDGE_MODE_OFF);
        m.set(CaptureRequest.STATISTICS_FACE_DETECT_MODE,
                CameraMetadata.STATISTICS_FACE_DETECT_MODE_OFF);
        m.set(CaptureRequest.SCALER_CROP_REGION,
                new Rect(0, 0, d.sizes.get(0).getWidth(), d.sizes.get(0).getHeight()));
        return m;
    }

    // --- opening -----------------------------------------------------------------------------

    @Override
    public ICameraDeviceUser connectDevice(ICameraDeviceCallbacks callbacks, String cameraId,
            int oomScoreOffset, int targetSdkVersion, CameraCompatibilityInfo compatInfo,
            AttributionSourceState clientAttribution, int devicePolicy, boolean sharedMode) {
        WindowsCamera.Device d = device(cameraId);
        String packageName = clientAttribution != null ? clientAttribution.packageName : null;
        if (!ownsAttribution(clientAttribution) || !hasCameraPermission(packageName)) {
            throw new ServiceSpecificException(ERROR_PERMISSION_DENIED, "package " + packageName
                    + " does not have " + Manifest.permission.CAMERA);
        }
        OpenCamera previous;
        ICameraDeviceUser connection;
        long identity = Binder.clearCallingIdentity();
        try {
            CameraAccess access = newCameraAccess(packageName, clientAttribution.attributionTag);
            CameraDeviceUser user = null;
            synchronized (access) {
                try {
                    access.watch();
                    user = new CameraDeviceUser(this, cameraId, d, callbacks, clientAttribution.attributionTag);
                    connection = StandIn.of(ICameraDeviceUser.class, user).asInterface();
                    access.onRevoked = user::disabled;
                    synchronized (mOpen) {
                        previous = mOpen.put(cameraId, new OpenCamera(user, access));
                    }
                } catch (RemoteException | SecurityException e) {
                    access.close();
                    throw new ServiceSpecificException(ERROR_DISABLED, "camera AppOps unavailable");
                } catch (RuntimeException | Error e) {
                    if (user != null) user.disconnect();
                    access.close();
                    throw e;
                }
            }
        } finally {
            Binder.restoreCallingIdentity(identity);
        }
        if (previous != null) {
            // A new client takes the camera, as cameraserver gives it to the newest.
            try {
                previous.user.evicted();
            } finally {
                previous.access.close();
            }
        }
        log("connectDevice " + cameraId + " (" + d.name + ") for " + packageName);
        return connection;
    }

    private OpenCamera owner(String cameraId, CameraDeviceUser user) {
        synchronized (mOpen) {
            OpenCamera opened = mOpen.get(cameraId);
            return opened != null && opened.user == user ? opened : null;
        }
    }

    boolean startCapture(String cameraId, CameraDeviceUser user) {
        OpenCamera opened = owner(cameraId, user);
        return opened != null && opened.access.startCapture();
    }

    void captureFailedToOpen(String cameraId, CameraDeviceUser user) {
        OpenCamera opened = owner(cameraId, user);
        if (opened != null) opened.access.finishCapture();
    }

    void closed(String cameraId, CameraDeviceUser user) {
        OpenCamera opened;
        synchronized (mOpen) {
            opened = mOpen.get(cameraId);
            if (opened == null || opened.user != user) return;
            mOpen.remove(cameraId);
        }
        opened.access.close();
    }

    private record OpenCamera(CameraDeviceUser user, CameraAccess access) {}

    static CameraAccess newCameraAccess(String packageName, String tag) {
        IBinder binder = ServiceManager.checkService(Context.APP_OPS_SERVICE);
        if (binder == null) {
            throw new ServiceSpecificException(ERROR_DISABLED, "camera AppOps unavailable");
        }
        return new CameraAccess(packageName, tag, binder);
    }

    /** Shared policy for the Camera2 and legacy camera owners. */
    static final class CameraAccess extends IAppOpsCallback.Stub
            implements IBinder.DeathRecipient {
        private final int uid = Process.myUid();
        private final String packageName;
        private final String tag;
        private final IBinder binder;
        private final IAppOpsService ops;
        private final IBinder token = new Binder();
        Runnable onRevoked;  // Guarded by this, assigned before publishing the owner.
        private boolean watching;
        private boolean linked;
        private boolean started;
        private boolean stopped;

        CameraAccess(String packageName, String tag, IBinder binder) {
            this.packageName = packageName;
            this.tag = tag;
            this.binder = binder;
            ops = IAppOpsService.Stub.asInterface(binder);
        }

        // Called with our monitor held through publication. A remote change cannot
        // disconnect this client before it is visible to the owner registry.
        void watch() throws RemoteException {
            binder.linkToDeath(this, 0);
            linked = true;
            watching = true;
            ops.startWatchingModeWithFlags(AppOpsManager.OP_CAMERA, packageName,
                    AppOpsManager.WATCH_FOREGROUND_CHANGES, this);
            int mode = ops.checkOperation(AppOpsManager.OP_CAMERA, uid, packageName);
            if (mode != AppOpsManager.MODE_ALLOWED) {
                int error = mode == AppOpsManager.MODE_IGNORED ? ERROR_DISABLED : ERROR_PERMISSION_DENIED;
                throw new ServiceSpecificException(error, "camera AppOps denied " + packageName);
            }
        }

        synchronized boolean startCapture() {
            if (stopped || onRevoked == null) return false;
            long identity = Binder.clearCallingIdentity();
            try {
                if (!hasCameraPermission(packageName)) return false;
                if (started) {
                    return ops.checkOperation(AppOpsManager.OP_CAMERA, uid, packageName)
                            == AppOpsManager.MODE_ALLOWED;
                }
                started = ops.startOperation(token, AppOpsManager.OP_CAMERA, uid, packageName, tag,
                        false, false, "camera capture", false, 0, -1).getOpMode()
                        == AppOpsManager.MODE_ALLOWED;
                return started;
            } catch (RemoteException | RuntimeException e) {
                return false;
            } finally {
                Binder.restoreCallingIdentity(identity);
            }
        }

        synchronized void finishCapture() {
            if (!started) return;
            started = false;
            long identity = Binder.clearCallingIdentity();
            try {
                ops.finishOperation(token, AppOpsManager.OP_CAMERA, uid, packageName, tag);
            } catch (RemoteException | RuntimeException e) {
                log("finishing camera AppOps for " + packageName + ": " + e);
            } finally {
                Binder.restoreCallingIdentity(identity);
            }
        }

        private boolean allowed() {
            long identity = Binder.clearCallingIdentity();
            try {
                return hasCameraPermission(packageName)
                        && ops.checkOperation(AppOpsManager.OP_CAMERA, uid, packageName)
                                == AppOpsManager.MODE_ALLOWED;
            } catch (RemoteException | RuntimeException e) {
                return false;
            } finally {
                Binder.restoreCallingIdentity(identity);
            }
        }

        @Override
        public void opChanged(int op, int changedUid, String name, String deviceId) {
            if (op == AppOpsManager.OP_CAMERA && uid == changedUid && packageName.equals(name)) {
                revoke(false);
            }
        }

        @Override
        public void binderDied() {
            revoke(true);
        }

        private void revoke(boolean authorityDied) {
            synchronized (this) {
                if (stopped || onRevoked == null) return;
            }
            // The permission and AppOps queries are remote: never hold this client's monitor
            // across them, so close() and capture accounting are not blocked by a slow service.
            if (!authorityDied && allowed()) return;
            Runnable notify;
            synchronized (this) {
                if (stopped || onRevoked == null) return;
                notify = onRevoked;
                onRevoked = null;
            }
            notify.run();
        }

        synchronized void close() {
            if (stopped) return;
            stopped = true;
            onRevoked = null;
            finishCapture();
            long identity = Binder.clearCallingIdentity();
            try {
                if (watching) ops.stopWatchingMode(this);
            } catch (RemoteException | RuntimeException e) {
                log("stopping camera AppOps watcher for " + packageName + ": " + e);
            } finally {
                Binder.restoreCallingIdentity(identity);
                if (linked) binder.unlinkToDeath(this, 0);
            }
        }
    }

    /** This camera service is local to the application process, not a remote cameraserver. */
    private static boolean ownsAttribution(AttributionSourceState source) {
        return source != null
                && (source.uid == USE_CALLING_UID || source.uid == Process.myUid())
                && (source.pid == USE_CALLING_PID || source.pid == Process.myPid());
    }

    /**
     * Query live runtime permission state on every open. Package names are attribution,
     * not authority: another installed package may be used only when it shares this UID.
     * Clear an incoming Binder identity because this local call opens the current app's
     * camera, just as an outgoing call to Android's cameraserver carries the app's UID.
     */
    static boolean hasCameraPermission(String packageName) {
        if (packageName == null || packageName.isEmpty()) return false;
        int uid = Process.myUid();
        int userId = UserHandle.getUserId(uid);
        long identity = Binder.clearCallingIdentity();
        try {
            IPackageManager packages = ActivityThread.getPackageManager();
            return packages != null && packages.getPackageUid(packageName, 0, userId) == uid
                    && packages.checkUidPermission(Manifest.permission.CAMERA, uid)
                            == PackageManager.PERMISSION_GRANTED;
        } catch (android.os.RemoteException | RuntimeException e) {
            log("checking " + packageName + "'s permissions: " + e);
            return false;
        } finally {
            Binder.restoreCallingIdentity(identity);
        }
    }
}
