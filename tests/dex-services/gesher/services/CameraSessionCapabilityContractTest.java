/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package gesher.services;

import android.graphics.ImageFormat;
import android.hardware.HardwareBuffer;
import android.hardware.ICameraService;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.ICameraDeviceCallbacks;
import android.hardware.camera2.ICameraDeviceUser;
import android.hardware.camera2.impl.CameraMetadataNative;
import android.hardware.camera2.params.MandatoryStreamCombination;
import android.hardware.camera2.params.MandatoryStreamCombination.MandatoryStreamInformation;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.ImageReader;
import android.os.ServiceSpecificException;
import android.util.Range;
import android.util.Size;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/**
 * Camera2 session capabilities (#56 C01): what CameraCharacteristics advertises comes from
 * the device's own modes (the natives' device line: sizes and the fastest rate Windows
 * offers at each), and session admission (the support query, createStream, endConfigure)
 * accepts exactly what is advertised. The devices are isolated fixtures (device lines as
 * Media Foundation's enumeration writes them); the characteristics, Android's own
 * StreamConfigurationMap and MandatoryStreamCombination over them, real ImageReader
 * surfaces and the production CameraDeviceUser admission run as in an app. No frames are
 * captured here: devices.apk's camera steps deliver the test camera's frames.
 */
public final class CameraSessionCapabilityContractTest {
    private static int checks;
    private static int combinationsAdmitted;

    private static void check(boolean value, String message) {
        checks++;
        if (!value) throw new AssertionError(message);
    }

    private static Method method(Class<?> type, String name, Class<?>... parameters)
            throws Exception {
        Method m = type.getDeclaredMethod(name, parameters);
        m.setAccessible(true);
        return m;
    }

    private static Object invoke(Method m, Object target, Object... args) throws Exception {
        try {
            return m.invoke(target, args);
        } catch (InvocationTargetException e) {
            Throwable cause = e.getCause();
            if (cause instanceof Exception) throw (Exception) cause;
            throw (Error) cause;
        }
    }

    private static Class<?> deviceClass;
    private static Method resolve, characteristics, defaultRequest, minFrameDuration;

    private static Object device(String line) throws Exception {
        List<?> devices = (List<?>) invoke(resolve, null, new String[] {line}, null, false,
                false);
        check(devices.size() == 1, "the device line parses: " + line);
        return devices.get(0);
    }

    @SuppressWarnings("unchecked")
    private static List<Size> sizes(Object device) throws Exception {
        return (List<Size>) deviceClass.getField("sizes").get(device);
    }

    private static long duration(Object device, Size size) throws Exception {
        return (Long) invoke(minFrameDuration, device, size);
    }

    private static CameraCharacteristics characteristicsOf(Object device) throws Exception {
        CameraMetadataNative m = (CameraMetadataNative) invoke(characteristics, null, device);
        m.setDisplaySize(new Size(1920, 1080));
        m.setCameraId(0);
        return new CameraCharacteristics(m);
    }

    // --- the natives' device lines ---------------------------------------------------------

    /** 1080p only at 5 fps, 720p at 29.97, VGA at 60, QVGA without a stated rate. */
    static final String RATES = "rates-fixture\tRate fixture\t"
            + "1920x1080@200000000,1280x720@33366667,640x480@16666667,320x240\t";

    private static void deviceLines() throws Exception {
        Object d = device(RATES);
        check(sizes(d).equals(List.of(new Size(1920, 1080), new Size(1280, 720),
                new Size(640, 480), new Size(320, 240))), "sizes in the device's order");
        check(duration(d, new Size(1920, 1080)) == 200_000_000L, "1080p's own rate (5 fps)");
        check(duration(d, new Size(1280, 720)) == 33_366_667L, "720p at 29.97 fps");
        check(duration(d, new Size(640, 480)) == 16_666_667L, "VGA at 60 fps");
        check(duration(d, new Size(320, 240)) == 33_333_334L,
                "a size without a stated rate: 30 fps (the selected-image camera's pace)");
        check(duration(d, new Size(800, 600)) == 0, "a size the device does not offer has none");
        Object old = device("old\tOld natives\t640x480,320x240\t");
        check(duration(old, new Size(640, 480)) == 33_333_334L, "a line without rates parses");

        // Every rate a size is offered at (the natives' "@D1/D2..."), fastest first.
        Object multi = device("multi\tMulti-rate\t640x480@33333334/16666667/66666667\t");
        long[] all = (long[]) invoke(method(deviceClass, "frameDurationsNs", Size.class), multi,
                new Size(640, 480));
        check(Arrays.equals(all, new long[] {16_666_667L, 33_333_334L, 66_666_667L}),
                "all of a size's rates are kept, fastest first: " + Arrays.toString(all));
        check(duration(multi, new Size(640, 480)) == 16_666_667L,
                "the minimum frame duration is the fastest rate's");
    }

    // --- CamcorderProfile sizes --------------------------------------------------------------

    @SuppressWarnings("unchecked")
    private static void profileSizes() throws Exception {
        Method list = method(Class.forName("com.gesher.server.CameraService"),
                "camcorderProfileSizeList", deviceClass);
        Object d = device("p\tProfiles\t1280x720,720x480,704x480,640x480,320x240\t");
        List<Size> sizes = (List<Size>) invoke(list, null, d);
        check(sizes.contains(new Size(720, 480)) && !sizes.contains(new Size(704, 480)),
                "QUALITY_480P is only the first of 720x480, 704x480, 640x480 offered: " + sizes);
        check(sizes.containsAll(List.of(new Size(1280, 720), new Size(640, 480),
                        new Size(320, 240))), "HIGH, LOW and the named sizes offered: " + sizes);
        Object tie = device("t\tTie\t800x600,960x500,400x300\t");
        sizes = (List<Size>) invoke(list, null, tie);
        check(sizes.get(0).equals(new Size(960, 500)),
                "HIGH among equal areas is the wider, as camcorder_profile.cc: " + sizes);
    }

    // --- characteristics -------------------------------------------------------------------

    private static Set<Size> set(Size[] sizes) {
        return new HashSet<>(Arrays.asList(sizes));
    }

    private static void advertised() throws Exception {
        Object d = device(RATES);
        CameraCharacteristics c = characteristicsOf(d);
        StreamConfigurationMap map = c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Set<Size> offered = new HashSet<>(sizes(d));
        check(set(map.getOutputSizes(ImageFormat.YUV_420_888)).equals(offered),
                "YUV_420_888 at exactly the device's sizes");
        check(set(map.getOutputSizes(ImageFormat.JPEG)).equals(offered),
                "JPEG at exactly the device's sizes");
        check(set(map.getOutputSizes(ImageFormat.PRIVATE)).equals(offered),
                "PRIVATE at exactly the device's sizes");
        check(map.getHighResolutionOutputSizes(ImageFormat.YUV_420_888) == null
                        || map.getHighResolutionOutputSizes(ImageFormat.YUV_420_888).length == 0,
                "no high-resolution (slower than 20 fps, BURST) sizes are claimed");
        int[] formats = {ImageFormat.YUV_420_888, ImageFormat.JPEG, ImageFormat.PRIVATE};
        for (int format : formats) {
            for (Size s : sizes(d)) {
                check(map.getOutputMinFrameDuration(format, s) == duration(d, s),
                        "format " + format + " " + s + ": the device's own frame duration");
                long stall = map.getOutputStallDuration(format, s);
                long bound = Math.max(duration(d, s),
                        ((long) s.getWidth() * s.getHeight() * 25_000_000L + 999_999L) / 1_000_000L);
                check(format == ImageFormat.JPEG ? stall == bound : stall == 0,
                        "format " + format + " " + s + ": stall " + stall);
            }
        }
        Range<Integer>[] ranges = c.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        check(new HashSet<>(Arrays.asList(ranges)).equals(Set.of(Range.create(30, 60),
                        Range.create(60, 60), Range.create(5, 5), Range.create(30, 30))),
                "[F/2, F] and [F, F] at the fastest real rate, and [x, x] for each"
                        + " CamcorderProfile rate (1080p's 5, 720p's 30): "
                        + Arrays.toString(ranges));
        for (Range<Integer> r : ranges) {
            check(r.getUpper() * duration(d, new Size(640, 480)) <= 1_000_000_000L + r.getUpper(),
                    "no range asks for more than the device's fastest size delivers");
        }
        CameraMetadataNative request = (CameraMetadataNative) invoke(defaultRequest, null, d,
                ICameraDeviceUser.TEMPLATE_PREVIEW);
        check(Range.create(30, 60).equals(request.get(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE)),
                "the preview template asks for [F/2, F]");
        request = (CameraMetadataNative) invoke(defaultRequest, null, d,
                ICameraDeviceUser.TEMPLATE_RECORD);
        check(Range.create(60, 60).equals(request.get(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE)),
                "the record template asks for the fixed [F, F]");

        Object uhd = device("uhd\t4K\t3840x2160@33333334,640x480@33333334\t");
        StreamConfigurationMap uhdMap = characteristicsOf(uhd)
                .get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        long uhdStall = uhdMap.getOutputStallDuration(ImageFormat.JPEG, new Size(3840, 2160));
        check(uhdStall == 207_360_000L,
                "a 4K JPEG stalls for its encode bound (25 ms per megapixel), not one frame: "
                        + uhdStall);
        check(uhdMap.getOutputStallDuration(ImageFormat.JPEG, new Size(640, 480)) == 33_333_334L,
                "a VGA JPEG's encode fits within its frame");

        Object slow = device("slow\tSlow fixture\t800x600@100000000,640x480@100000000\t");
        Range<Integer>[] slowRanges = characteristicsOf(slow)
                .get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        check(Arrays.asList(slowRanges).equals(List.of(Range.create(5, 10), Range.create(10, 10))),
                "a 10 fps camera claims no 15 or 30 fps range: " + Arrays.toString(slowRanges));
        Range<Integer>[] r75 = characteristicsOf(device("r75\t7.5 fps\t640x480@133333334\t"))
                .get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        check(Arrays.asList(r75).equals(List.of(Range.create(3, 7), Range.create(7, 7))),
                "7.5 fps is rounded down, never up to 8: " + Arrays.toString(r75));
        Range<Integer>[] ntsc = characteristicsOf(device("ntsc\t29.97 fps\t1280x720@33366667\t"))
                .get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        check(Arrays.asList(ntsc).equals(List.of(Range.create(15, 30), Range.create(30, 30))),
                "29.97 fps counts as 30: " + Arrays.toString(ntsc));
        CameraMetadataNative slowRequest = (CameraMetadataNative) invoke(defaultRequest, null,
                slow, ICameraDeviceUser.TEMPLATE_RECORD);
        check(Range.create(10, 10).equals(
                        slowRequest.get(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE)),
                "a 10 fps camera's record template asks for its own 10 fps");

        check(c.get(CameraCharacteristics.INFO_SUPPORTED_HARDWARE_LEVEL)
                        == CameraMetadata.INFO_SUPPORTED_HARDWARE_LEVEL_EXTERNAL,
                "an EXTERNAL camera, as Android's USB cameras");
        check(Arrays.equals(c.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES),
                        new int[] {CameraMetadata.REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE}),
                "BACKWARD_COMPATIBLE only (no logical multi-camera, burst, raw or reprocessing)");
        check(c.getPhysicalCameraIds().isEmpty(), "no physical camera ids");
        check(c.getAvailableCaptureResultKeys().contains(CaptureResult.SENSOR_FRAME_DURATION)
                        && !c.getAvailableCaptureResultKeys()
                                .contains(CaptureResult.SENSOR_EXPOSURE_TIME),
                "results list the frame duration and no unmeasured exposure time");
        check(c.get(CameraCharacteristics.REQUEST_MAX_NUM_OUTPUT_PROC) == 3
                        && c.get(CameraCharacteristics.REQUEST_MAX_NUM_OUTPUT_PROC_STALLING) == 1
                        && c.get(CameraCharacteristics.REQUEST_MAX_NUM_OUTPUT_RAW) == 0,
                "three processed outputs and one JPEG output");
    }

    // --- admission ---------------------------------------------------------------------------

    private static Constructor<?> cameraConstructor;
    private static Object service;

    private static ICameraDeviceUser camera(Object device) throws Exception {
        Object c = cameraConstructor.newInstance(service, "capability-fixture", device,
                new ICameraDeviceCallbacks.Default());
        // No physical source: the producer stays paused, only admission runs.
        Field thread = c.getClass().getDeclaredField("mThread");
        thread.setAccessible(true);
        thread.set(c, new Thread());
        return (ICameraDeviceUser) c;
    }

    private static SessionConfiguration session(List<OutputConfiguration> outputs) {
        return new SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs,
                Runnable::run, new CameraCaptureSession.StateCallback() {
                    @Override public void onConfigured(CameraCaptureSession session) {}
                    @Override public void onConfigureFailed(CameraCaptureSession session) {}
                });
    }

    private static ImageReader reader(Size size, int format) {
        return ImageReader.newInstance(size.getWidth(), size.getHeight(), format, 2);
    }

    /** A YUV reader whose consumer is not flexible (a video encoder's usage). */
    private static ImageReader encoderReader(Size size) {
        return encoderReader(size, ImageFormat.YUV_420_888);
    }

    /** A reader of {@code format} whose consumer is not flexible. */
    private static ImageReader encoderReader(Size size, int format) {
        try {
            return new ImageReader.Builder(size.getWidth(), size.getHeight())
                    .setImageFormat(format).setMaxImages(2)
                    .setUsage(HardwareBuffer.USAGE_VIDEO_ENCODE).build();
        } catch (IllegalArgumentException e) {
            // A GPU render target is not a flexible consumer either.
            return new ImageReader.Builder(size.getWidth(), size.getHeight())
                    .setImageFormat(format).setMaxImages(2)
                    .setUsage(HardwareBuffer.USAGE_GPU_COLOR_OUTPUT).build();
        }
    }

    private interface Operation {
        void run() throws Exception;
    }

    private static void rejects(Operation operation, String message) throws Exception {
        try {
            operation.run();
        } catch (ServiceSpecificException e) {
            check(e.errorCode == ICameraService.ERROR_ILLEGAL_ARGUMENT,
                    message + ": ERROR_ILLEGAL_ARGUMENT (IllegalArgumentException, onConfigureFailed)");
            return;
        }
        throw new AssertionError(message + ": admitted");
    }

    /** Queries, then creates, every output; true when all are admitted. Streams deleted. */
    private static boolean admits(ICameraDeviceUser camera, List<ImageReader> readers)
            throws Exception {
        List<OutputConfiguration> outputs = new ArrayList<>();
        for (ImageReader r : readers) outputs.add(new OutputConfiguration(r.getSurface()));
        boolean supported = camera.isSessionConfigurationSupported(session(outputs));
        if (supported) {
            List<Integer> streams = new ArrayList<>();
            camera.beginConfigure();
            for (OutputConfiguration o : outputs) streams.add(camera.createStream(o));
            for (int id : streams) camera.deleteStream(id);
        }
        return supported;
    }

    private static void mandatoryCombinations() throws Exception {
        Object d = device(RATES);
        CameraCharacteristics c = characteristicsOf(d);
        MandatoryStreamCombination[] combinations =
                c.get(CameraCharacteristics.SCALER_MANDATORY_STREAM_COMBINATIONS);
        check(combinations != null && combinations.length >= 14,
                "Android's EXTERNAL (legacy and limited) mandatory combinations: "
                        + (combinations == null ? "none" : combinations.length));
        boolean recordAt720p = false;
        ICameraDeviceUser camera = camera(d);
        try {
            for (MandatoryStreamCombination combination : combinations) {
                List<ImageReader> readers = new ArrayList<>();
                try {
                    for (MandatoryStreamInformation stream : combination.getStreamsInformation()) {
                        check(!stream.isInput(), "no input streams are mandatory");
                        Size size = stream.getAvailableSizes().get(0);
                        check(sizes(d).contains(size), combination.getDescription()
                                + ": a stream at an advertised size " + size);
                        readers.add(reader(size, stream.getFormat()));
                    }
                    if (combination.getDescription().toString()
                            .startsWith("High-resolution video recording")) {
                        recordAt720p = combination.getStreamsInformation().get(1)
                                .getAvailableSizes().get(0).equals(new Size(1280, 720));
                    }
                    check(admits(camera, readers), combination.getDescription()
                            + ": the support query and stream creation admit it");
                    ++combinationsAdmitted;
                } finally {
                    for (ImageReader r : readers) r.close();
                }
            }
        } finally {
            camera.disconnect();
        }
        check(recordAt720p, "RECORD is the largest size that really runs at 30 fps (720p),"
                + " not the 5 fps 1080p");
    }

    private static void eachAdvertisedOutput() throws Exception {
        Object d = device(RATES);
        ICameraDeviceUser camera = camera(d);
        try {
            int[] formats = {ImageFormat.YUV_420_888, ImageFormat.JPEG, ImageFormat.PRIVATE};
            for (int format : formats) {
                for (Size s : sizes(d)) {
                    try (ImageReader r = reader(s, format)) {
                        check(admits(camera, List.of(r)),
                                "format " + format + " at " + s + " is admitted");
                    }
                }
            }
            // A video encoder's YUV consumer: exactly the advertised sizes.
            try (ImageReader offered = encoderReader(new Size(640, 480));
                    ImageReader other = encoderReader(new Size(800, 600))) {
                check(admits(camera, List.of(offered)), "an encoder consumer at 640x480");
                OutputConfiguration odd = new OutputConfiguration(other.getSurface());
                check(!camera.isSessionConfigurationSupported(session(List.of(odd))),
                        "an encoder consumer at 800x600 (not offered) fails the query");
                rejects(() -> camera.createStream(odd), "an encoder consumer at 800x600");
            }
            // The same rule for a PRIVATE consumer that is not flexible (an encoder's).
            try (ImageReader offered = encoderReader(new Size(640, 480), ImageFormat.PRIVATE);
                    ImageReader other = encoderReader(new Size(800, 600), ImageFormat.PRIVATE)) {
                check(admits(camera, List.of(offered)), "a PRIVATE encoder consumer at 640x480");
                OutputConfiguration odd = new OutputConfiguration(other.getSurface());
                check(!camera.isSessionConfigurationSupported(session(List.of(odd))),
                        "a PRIVATE encoder consumer at 800x600 (not offered) fails the query");
                rejects(() -> camera.createStream(odd), "a PRIVATE encoder consumer at 800x600");
            }
            // A flexible consumer of another size is admitted: its frames are scaled to it.
            try (ImageReader flexible = reader(new Size(800, 600), ImageFormat.YUV_420_888)) {
                check(admits(camera, List.of(flexible)),
                        "a CPU-read YUV reader of another size (flexible consumer)");
            }
            // More outputs than REQUEST_MAX_NUM_OUTPUT_STREAMS.
            List<ImageReader> four = new ArrayList<>();
            ImageReader jpegA = reader(new Size(640, 480), ImageFormat.JPEG);
            ImageReader jpegB = reader(new Size(320, 240), ImageFormat.JPEG);
            try {
                for (int i = 0; i < 4; i++) four.add(reader(new Size(640, 480), ImageFormat.YUV_420_888));
                List<OutputConfiguration> outputs = new ArrayList<>();
                for (ImageReader r : four) outputs.add(new OutputConfiguration(r.getSurface()));
                check(!camera.isSessionConfigurationSupported(session(outputs)),
                        "four processed outputs fail the query");
                check(!camera.isSessionConfigurationSupported(session(List.of(
                                new OutputConfiguration(jpegA.getSurface()),
                                new OutputConfiguration(jpegB.getSurface())))),
                        "two JPEG outputs fail the query");
                camera.beginConfigure();
                List<Integer> streams = new ArrayList<>();
                for (OutputConfiguration o : outputs) streams.add(camera.createStream(o));
                rejects(() -> camera.endConfigure(ICameraDeviceUser.NORMAL_MODE, null, 0),
                        "configuring four processed outputs");
                for (int id : streams) camera.deleteStream(id);
            } finally {
                for (ImageReader r : four) r.close();
                jpegA.close();
                jpegB.close();
            }
        } finally {
            camera.disconnect();
        }
    }

    /** Results carry the frame duration of the session's mode, and no exposure time. */
    private static void results() throws Exception {
        Class<?> cameraClass = Class.forName("com.gesher.server.CameraDeviceUser");
        Method result = method(cameraClass, "result", CameraMetadataNative.class, long.class,
                int.class, boolean.class, long.class);
        CameraMetadataNative settings = new CameraMetadataNative();
        CameraMetadataNative r = (CameraMetadataNative) invoke(result, null, settings, 5L, 0,
                false, 200_000_000L);
        check(r.get(CaptureResult.SENSOR_FRAME_DURATION) == 200_000_000L,
                "a 5 fps mode's results report its 200 ms frame duration");
        check(r.get(CaptureResult.SENSOR_EXPOSURE_TIME) == null,
                "no exposure time is reported: Windows does not measure one");
        r = (CameraMetadataNative) invoke(result, null, settings, 5L, 0, false, 16_666_667L);
        check(r.get(CaptureResult.SENSOR_FRAME_DURATION) == 16_666_667L,
                "a 60 fps mode's results report 16.7 ms");
        r = (CameraMetadataNative) invoke(result, null, settings, 5L, 0, false, 0L);
        check(r.get(CaptureResult.SENSOR_FRAME_DURATION) == 33_333_333L,
                "a mode without a stated rate reports the nominal 30 fps");
    }

    public static void main(String[] args) throws Exception {
        System.loadLibrary("android_runtime");
        Class<?> windowsCamera = Class.forName("com.gesher.server.WindowsCamera");
        deviceClass = Class.forName("com.gesher.server.WindowsCamera$Device");
        resolve = method(windowsCamera, "resolveDevices", String[].class, String.class,
                boolean.class, boolean.class);
        minFrameDuration = method(deviceClass, "minFrameDurationNs", Size.class);
        Class<?> serviceClass = Class.forName("com.gesher.server.CameraService");
        characteristics = method(serviceClass, "characteristics", deviceClass);
        defaultRequest = method(serviceClass, "defaultRequest", deviceClass, int.class);
        service = serviceClass.getMethod("get").invoke(null);
        // media.camera in this process's ServiceManager cache, as in an app process of the
        // Gesher device (Services.installInProcess): MandatoryStreamCombination asks
        // CameraManager whether the camera is a hidden physical one, and this process has
        // no servicemanager to look it up in.
        serviceClass.getMethod("installInProcess").invoke(null);
        Class<?> cameraClass = Class.forName("com.gesher.server.CameraDeviceUser");
        cameraConstructor = cameraClass.getDeclaredConstructors()[0];
        cameraConstructor.setAccessible(true);

        deviceLines();
        profileSizes();
        advertised();
        mandatoryCombinations();
        eachAdvertisedOutput();
        results();
        System.out.println("CameraSessionCapabilityContractTest: device rates, advertised sizes,"
                + " frame durations and FPS ranges, " + combinationsAdmitted
                + " mandatory combinations admitted, unadvertised outputs refused passed; checks="
                + checks);
    }
}
