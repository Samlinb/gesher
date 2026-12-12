/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.hardware.ICameraService;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CameraMetadataInfo;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.ICameraDeviceCallbacks;
import android.hardware.camera2.ICameraDeviceUser;
import android.hardware.camera2.impl.CameraMetadataNative;
import android.hardware.camera2.impl.CaptureResultExtras;
import android.hardware.camera2.impl.PhysicalCaptureResultInfo;
import android.hardware.camera2.params.DynamicRangeProfiles;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.utils.SubmitInfo;
import android.hardware.camera2.utils.SurfaceUtils;
import android.hardware.common.fmq.MQDescriptor;
import android.os.ServiceSpecificException;
import android.os.SystemClock;
import android.util.Range;
import android.util.Size;
import android.view.Surface;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collection;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * An open camera (cameraserver's CameraDeviceClient): streams, requests and a capture
 * thread that reads frames from {@link WindowsCamera} and hands each request's targets
 * their frame ({@link CameraFrames}), then reports onCaptureStarted and the result.
 * Single captures go before the repeating request; frame numbers count up in the order
 * frames are made (a burst's at submission, so SubmitInfo can tell its last one).
 */
public final class CameraDeviceUser extends ICameraDeviceUser.Default {
    /** How long endConfigure waits for the device to open. */
    private static final long OPEN_WAIT_MS = 10_000;

    /** One configured output. */
    private static final class Stream {
        final List<Surface> surfaces;
        final int format;
        final Size size;

        Stream(List<Surface> surfaces, int format, Size size) {
            this.surfaces = surfaces;
            this.format = format;
            this.size = size;
        }
    }

    /** One frame to make: a request's copy, its id and its frame number. */
    private static final class Frame {
        final Request request;
        final int subsequenceId;
        long frameNumber;
        boolean imageCaptured; // Updated under mLock before publishing any output buffer.
        final CameraCallbacks.FrameCallbacks callbacks;

        Frame(Request request, int subsequenceId, long frameNumber,
                CameraCallbacks.FrameCallbacks callbacks) {
            this.request = request;
            this.subsequenceId = subsequenceId;
            this.frameNumber = frameNumber;
            this.callbacks = callbacks;
        }
    }

    /** Opt-in capture-thread timings; all fields belong to that thread. */
    private static final class CaptureTiming {
        static final int NEXT = 0, SETUP = 1, READ = 2, STARTED = 3;
        static final int DELIVERY = 4, METADATA = 5, RESULT = 6, TAIL = 7;
        static final String[] NAMES = {
                "next", "setup", "read", "started", "delivery", "metadata", "result", "tail"};
        final long[] total = new long[NAMES.length], maximum = new long[NAMES.length];
        final long startNs = System.nanoTime();
        long frames, readErrors, callbackErrors, deliveries, deliveryErrors, idleTailNs;
        long lastNs;
        int phase;

        void add(int which, long nanos) {
            total[which] += nanos;
            maximum[which] = Math.max(maximum[which], nanos);
        }

        void begin(long beforeNext) {
            long now = System.nanoTime();
            add(NEXT, now - beforeNext);
            ++frames;
            phase = SETUP;
            lastNs = now;
        }

        void advance(int nextPhase) {
            long now = System.nanoTime();
            add(phase, now - lastNs);
            phase = nextPhase;
            lastNs = now;
        }

        void end() {
            add(phase, System.nanoTime() - lastNs);
        }

        void log(String cameraId) {
            StringBuilder phases = new StringBuilder();
            for (int i = 0; i < NAMES.length; ++i) {
                if (i != 0) phases.append(", ");
                phases.append(NAMES[i]).append(' ').append(total[i] / 1000)
                        .append('/').append(maximum[i] / 1000);
            }
            CameraService.log("capture phase trace: camera " + cameraId + ", frames " + frames
                    + ", read errors " + readErrors + ", callback errors " + callbackErrors
                    + ", deliveries " + deliveries + ", delivery errors " + deliveryErrors
                    + "; phase total/max us [" + phases + "]; idle tail us " + idleTailNs / 1000
                    + "; loop start/end ns " + startNs + ".." + System.nanoTime());
        }
    }

    /** The producer selected for an admitted request, independent of later list indices. */
    private record Target(int streamId, Surface surface, int format, Size size) {}

    /** A submitted request, copied (the app may reuse its own). */
    private static final class Request {
        final int requestId;
        final CameraMetadataNative settings;
        final Target[] targets;
        final long retainedBytes;
        final long frameBytes;

        Request(int requestId, CaptureRequest request, Map<Integer, Stream> configuredStreams) {
            this.requestId = requestId;
            int[] streams = request.getStreamIds();
            int[] surfaces = request.getSurfaceIds();
            if ((streams != null && streams.length > CameraCallbacks.MAX_TARGETS)
                    || (surfaces != null && surfaces.length > CameraCallbacks.MAX_TARGETS)) {
                throw CameraCallbacks.full();
            }
            int count = streams != null ? streams.length : 0;
            if (count != (surfaces != null ? surfaces.length : 0)) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "each request target requires a stream and surface index");
            }
            targets = new Target[count];
            for (int i = 0; i < count; i++) {
                int streamId = streams[i];
                int surfaceId = surfaces[i];
                Stream stream = configuredStreams.get(streamId);
                if (stream == null) {
                    throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                            "request targets stream " + streamId + ", not configured");
                }
                if (surfaceId < 0 || surfaceId >= stream.surfaces.size()) {
                    throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                            "request targets invalid surface index " + surfaceId
                                    + " for stream " + streamId);
                }
                targets[i] = new Target(streamId, stream.surfaces.get(surfaceId),
                        stream.format, stream.size);
            }
            this.settings = request.getNativeCopy();
            long metadata = CameraCallbacks.metadataBytes(settings);
            retainedBytes = metadata + 48L * targets.length + 256;
            // Result metadata clones the request and adds a fixed set of tags.
            // The native buffer grows geometrically; reserve its doubled capacity,
            // new tags, callback nodes and the retained source before capture starts.
            frameBytes = retainedBytes + 2 * metadata + 4096 + 256L * targets.length;
        }

        boolean usesSurface(int streamId, Surface surface) {
            for (Target target : targets) {
                if (target.streamId == streamId && (surface == null || target.surface == surface)) {
                    return true;
                }
            }
            return false;
        }
    }

    private final CameraService mService;
    private final String mCameraId;
    private final WindowsCamera.Device mDevice;
    private final CameraCallbacks mCallbackQueue;

    private final Object mLock = new Object();
    private final Map<Integer, Stream> mStreams = new HashMap<>();
    private final ArrayDeque<Frame> mQueue = new ArrayDeque<>();
    private Request[] mRepeating;
    private CameraCallbacks.Retained mRepeatingStorage;
    private int mRepeatingIndex;
    private Frame mActive;
    private int mRepeatingId = -1;
    private long mRepeatingLastFrame = NO_IN_FLIGHT_REPEATING_FRAMES;
    private int mNextStreamId;
    private int mNextRequestId;
    private long mNextFrameNumber;
    private boolean mBusy;
    private boolean mIdleReported = true;
    private boolean mDisconnected;
    /** A device open is in flight (guarded by mLock); a disconnect waits for it to settle. */
    private boolean mOpening;
    /** endConfigure asks the capture thread to open the device at the session's size. */
    private boolean mOpenWanted;
    private Thread mThread;
    private CameraCallbacks.Retained mProducerLifetime;
    private WindowsCamera.Capture mCapture;
    /** This client's camera-or-image answer (CameraImageSource), kept across reopens. */
    private final CameraImageSource.Choice mSourceChoice = new CameraImageSource.Choice();
    /** The size {@link #mCapture} was opened for (the largest stream's then). */
    private Size mCaptureFor;
    /**
     * The AE target FPS range maximum {@link #mCapture}'s rate was last chosen for (0: none
     * yet, the open size's fastest rate); the capture thread's.
     */
    private int mRateRequested;
    /** The maximum whose switch last failed (logged once), 0 none; the capture thread's. */
    private int mRateFailed;
    /** E_NOTIMPL: a capture with no rates to choose from. */
    private static final int E_NOTIMPL = 0x80004001;
    /**
     * The AF state machine over {@link #mCapture}'s focus control, for a camera with real
     * autofocus (null for a fixed-focus one); the capture thread's alone.
     */
    private CameraAutoFocus mAutoFocus;
    private final String mAttributionTag;

    CameraDeviceUser(CameraService service, String cameraId, WindowsCamera.Device device,
            ICameraDeviceCallbacks callbacks) {
        this(service, cameraId, device, callbacks, null);
    }

    CameraDeviceUser(CameraService service, String cameraId, WindowsCamera.Device device,
            ICameraDeviceCallbacks callbacks, String attributionTag) {
        mService = service;
        mAttributionTag = attributionTag;
        mCameraId = cameraId;
        mDevice = device;
        mCallbackQueue = new CameraCallbacks(cameraId, callbacks, () -> {
            synchronized (mLock) { mLock.notifyAll(); }
        });
    }

    // --- configuration -----------------------------------------------------------------------

    @Override
    public void beginConfigure() {
        checkConnected();
    }

    @Override
    public int[] endConfigure(int operatingMode, CameraMetadataNative sessionParams,
            long startTimeMs) {
        checkConnected();
        checkSessionMode(operatingMode);
        synchronized (mLock) {
            if (!withinStreamLimits(mStreams.values())) {
                // As a camera HAL refuses a configuration beyond its advertised
                // REQUEST_MAX_NUM_OUTPUT_STREAMS: the session's onConfigureFailed.
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "the session's outputs exceed REQUEST_MAX_NUM_OUTPUT_STREAMS");
            }
        }
        // cameraserver configures the device's streams here, before the session reports
        // onConfigured; requests then start at the stream rate. Open the Windows device at
        // the session's size now, on the capture thread that owns it, instead of on the
        // first request: its open (a Media Foundation source reader and its video
        // processing, up to seconds when cold) would otherwise come between
        // setRepeatingRequest and the first frame. A failed open is retried, and
        // reported, by the first request, as before.
        synchronized (mLock) {
            if (!mStreams.isEmpty()) {
                mOpenWanted = true;
                startThreadLocked();
                mLock.notifyAll();
                long deadline = SystemClock.uptimeMillis() + OPEN_WAIT_MS;
                while (mOpenWanted && !mDisconnected) {
                    long left = deadline - SystemClock.uptimeMillis();
                    if (left <= 0) break;  // the first request waits for the rest
                    try {
                        mLock.wait(left);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        break;
                    }
                }
            }
        }
        checkConnected();
        return new int[0];
    }

    @Override
    public boolean isSessionConfigurationSupported(SessionConfiguration sessionConfiguration) {
        checkConnected();
        if (sessionConfiguration == null) {
            throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                    "session configuration is required");
        }
        checkSessionMode(sessionConfiguration.getSessionType());
        List<OutputConfiguration> outputs = sessionConfiguration.getOutputConfigurations();
        if (sessionConfiguration.getInputConfiguration() != null || outputs.isEmpty()) return false;
        List<Stream> streams = new ArrayList<>();
        for (OutputConfiguration output : outputs) {
            Stream stream = configuredStream(output, mDevice);
            if (stream == null) return false;
            streams.add(stream);
        }
        return withinStreamLimits(streams);
    }

    /**
     * Whether the outputs fit REQUEST_MAX_NUM_OUTPUT_STREAMS: at most
     * {@link CameraService#MAX_PROCESSED_STREAMS} processed outputs and
     * {@link CameraService#MAX_STALLING_STREAMS} JPEG output (a shared output is one).
     */
    private static boolean withinStreamLimits(Collection<Stream> streams) {
        int processed = 0, stalling = 0;
        for (Stream s : streams) {
            if (s.format == CameraService.HAL_BLOB) ++stalling;
            else ++processed;
        }
        return processed <= CameraService.MAX_PROCESSED_STREAMS
                && stalling <= CameraService.MAX_STALLING_STREAMS;
    }

    private static void checkSessionMode(int operatingMode) {
        if (operatingMode != NORMAL_MODE) {
            throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                    "operating mode " + operatingMode + " is not supported");
        }
    }

    /**
     * Resolve only outputs the capture loop can deliver, without opening the source. An
     * output whose consumer is not flexible (SurfaceUtils' isFlexibleConsumer: no CPU-read,
     * GPU-sampled or composer use, or a video encoder's), in any format, must have one of
     * {@code device}'s sizes: cameraserver rounds only a flexible consumer's size, and an
     * EXTERNAL camera refuses any other. A flexible consumer of another size gets the
     * device's frames scaled to its own size (cameraserver would round it to the nearest
     * offered size). Gesher's window and codec input surfaces report a preview usage
     * (GPU-sampled and CPU-read: compat/devices/camera_frames.cc), so they are flexible.
     */
    private static Stream configuredStream(OutputConfiguration config,
            WindowsCamera.Device device) {
        if (config == null || config.isForPhysicalCamera()
                || config.getDynamicRangeProfile() != DynamicRangeProfiles.STANDARD
                || config.getRotation() != OutputConfiguration.ROTATION_0) return null;
        List<Surface> surfaces = List.copyOf(config.getSurfaces());
        if (surfaces.isEmpty()) return null;
        try {
            Surface first = surfaces.get(0);
            int format = SurfaceUtils.getSurfaceFormat(first);
            Size size = SurfaceUtils.getSurfaceSize(first);
            if (size.getWidth() <= 0 || size.getHeight() <= 0
                    || !CameraService.supportsOutputFormat(format)) return null;
            if (format == CameraService.HAL_BLOB
                    && ((size.getWidth() & 1) != 0 || (size.getHeight() & 1) != 0)) return null;
            if (!admitsSize(first, format, size, device)) return null;
            for (int i = 1; i < surfaces.size(); ++i) {
                Surface surface = surfaces.get(i);
                Size target = SurfaceUtils.getSurfaceSize(surface);
                if (target.getWidth() <= 0 || target.getHeight() <= 0
                        || SurfaceUtils.getSurfaceFormat(surface) != format
                        || !admitsSize(surface, format, target, device)) return null;
                // The capture loop encodes the JPEG once per stream at its configured size.
                if (format == CameraService.HAL_BLOB && !target.equals(size)) return null;
            }
            return new Stream(surfaces, format, size);
        } catch (IllegalArgumentException e) {
            // SurfaceUtils reports an abandoned consumer this way.
            return null;
        }
    }

    /** {@link #configuredStream}'s size rule for one surface. */
    private static boolean admitsSize(Surface surface, int format, Size size,
            WindowsCamera.Device device) {
        if (SurfaceUtils.isFlexibleConsumer(surface)) return true;
        return device != null && device.offers(size);
    }

    private Stream requireStream(OutputConfiguration config) {
        Stream stream = configuredStream(config, mDevice);
        if (stream == null) {
            throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                    "unsupported camera output configuration");
        }
        return stream;
    }

    @Override
    public int createStream(OutputConfiguration config) {
        checkConnected();
        Stream s = requireStream(config);
        synchronized (mLock) {
            checkConnected();
            int id = mNextStreamId++;
            mStreams.put(id, s);
            CameraService.log("createStream " + id + ": format 0x" + Integer.toHexString(s.format)
                    + ", " + s.size + (CameraFrames.isReader(s.surfaces.get(0)) ? ", an ImageReader"
                    : ", a window surface"));
            return id;
        }
    }

    @Override
    public void deleteStream(int streamId) {
        synchronized (mLock) {
            checkConnected();
            if (!mStreams.containsKey(streamId)) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "unknown camera stream " + streamId);
            }
            if (hasPendingTarget(streamId, null)) {
                throw new ServiceSpecificException(ICameraService.ERROR_INVALID_OPERATION,
                        "stream " + streamId + " has pending requests");
            }
            mStreams.remove(streamId);
        }
    }

    @Override
    public void updateOutputConfiguration(int streamId, OutputConfiguration config) {
        checkConnected();
        Stream updated = requireStream(config);
        synchronized (mLock) {
            checkConnected();
            Stream stream = mStreams.get(streamId);
            if (stream == null) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "unknown camera stream " + streamId);
            }
            // The stream keeps the format and size it was configured with. A shared
            // non-BLOB output's surfaces may differ in size, so the new first surface
            // is not compared with the old one; BLOB surfaces all match the stream's
            // configured size, as its JPEG is encoded once at that size.
            if (updated.format != stream.format
                    || (stream.format == CameraService.HAL_BLOB && !updated.size.equals(stream.size))) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "cannot change the format or size of a configured camera output");
            }
            updated = new Stream(updated.surfaces, stream.format, stream.size);
            for (Surface surface : stream.surfaces) {
                if (!updated.surfaces.contains(surface) && hasPendingTarget(streamId, surface)) {
                    throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                            "cannot remove a surface with pending requests");
                }
            }
            mStreams.put(streamId, updated);
        }
    }

    /** Called under mLock, which also serializes admission, frame selection and completion. */
    private boolean hasPendingTarget(int streamId, Surface surface) {
        if (mActive != null && mActive.request.usesSurface(streamId, surface)) return true;
        for (Frame frame : mQueue) {
            if (frame.request.usesSurface(streamId, surface)) return true;
        }
        if (mRepeating != null) {
            for (Request request : mRepeating) {
                if (request.usesSurface(streamId, surface)) return true;
            }
        }
        return false;
    }

    @Override
    public void finalizeOutputConfigurations(int streamId, OutputConfiguration config) {
        updateOutputConfiguration(streamId, config);
    }

    @Override
    public int createInputStream(int width, int height, int format, boolean isMultiResolution) {
        throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                "reprocessing is not supported");
    }

    @Override
    public void prepare(int streamId) {
        synchronized (mLock) {
            checkConnected();
            mCallbackQueue.prepared(streamId);
        }
    }

    @Override
    public void prepare2(int maxCount, int streamId) {
        prepare(streamId);
    }

    @Override
    public void tearDown(int streamId) {
    }

    @Override
    public CameraMetadataNative createDefaultRequest(int templateId) {
        checkConnected();
        return CameraService.defaultRequest(mDevice, templateId);
    }

    @Override
    public CameraMetadataNative getCameraInfo() {
        return CameraService.characteristics(mDevice);
    }

    @Override
    public MQDescriptor getCaptureResultMetadataQueue() {
        // No fast message queue: results come in the callbacks.
        return new MQDescriptor();
    }

    @Override
    public boolean isPrimaryClient() {
        return true;
    }

    @Override
    public int getGlobalAudioRestriction() {
        return AUDIO_RESTRICTION_NONE;
    }

    @Override
    public void setCameraAudioRestriction(int mode) {
    }

    // --- requests ------------------------------------------------------------------------------

    @Override
    public SubmitInfo submitRequest(CaptureRequest request, boolean streaming) {
        return submitRequestList(new CaptureRequest[] {request}, streaming);
    }

    @Override
    public SubmitInfo submitRequestList(CaptureRequest[] requests, boolean streaming) {
        checkConnected();
        if (requests == null || requests.length == 0) {
            throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                    "no requests");
        }
        synchronized (mLock) {
            checkConnected();
            if (requests.length > CameraCallbacks.MAX_FRAMES
                    || (!streaming && !mCallbackQueue.hasFrameCapacity(requests.length))) {
                throw CameraCallbacks.full();
            }
            int requestId = mNextRequestId;
            Request[] copies = new Request[requests.length];
            long[] frameBytes = new long[requests.length];
            long retainedBytes = 0;
            long largestFrame = 0;
            for (int i = 0; i < requests.length; i++) {
                if (requests[i] == null) {
                    throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                            "null capture request");
                }
                copies[i] = new Request(requestId, requests[i], mStreams);
                frameBytes[i] = copies[i].frameBytes;
                largestFrame = Math.max(largestFrame, frameBytes[i]);
                retainedBytes += copies[i].retainedBytes;
                if (retainedBytes > CameraCallbacks.MAX_BYTES) throw CameraCallbacks.full();
            }
            SubmitInfo info;
            if (streaming) {
                // The immutable repeating template must leave room for EACH
                // subsequence to produce a frame. Otherwise no callback exists
                // that could ever release the missing credit, so next() stalls.
                if (largestFrame > CameraCallbacks.MAX_BYTES - retainedBytes) {
                    throw CameraCallbacks.full();
                }
                CameraCallbacks.Retained storage = mCallbackQueue.retain(retainedBytes);
                if (storage == null) throw CameraCallbacks.full();
                info = new SubmitInfo(requestId, mRepeatingLastFrame);
                clearRepeatingLocked();
                mRepeating = copies;
                mRepeatingStorage = storage;
                mRepeatingIndex = 0;
                mRepeatingId = requestId;
                mRepeatingLastFrame = NO_IN_FLIGHT_REPEATING_FRAMES;
            } else {
                CameraCallbacks.FrameCallbacks[] callbacks = mCallbackQueue.reserve(frameBytes);
                if (callbacks == null) throw CameraCallbacks.full();
                long last = -1;
                for (int i = 0; i < copies.length; i++) {
                    last = mNextFrameNumber++;
                    mQueue.add(new Frame(copies[i], i, last, callbacks[i]));
                }
                info = new SubmitInfo(requestId, last);
            }
            ++mNextRequestId;
            startThreadLocked();
            mIdleReported = false;
            mLock.notifyAll();
            return info;
        }
    }

    private void clearRepeatingLocked() {
        mRepeating = null;
        mRepeatingId = -1;
        if (mRepeatingStorage != null) {
            mRepeatingStorage.close();
            mRepeatingStorage = null;
        }
    }

    @Override
    public long cancelRequest(int requestId) {
        synchronized (mLock) {
            if (requestId != mRepeatingId || mRepeating == null) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "request " + requestId + " is not the repeating request");
            }
            clearRepeatingLocked();
            long last = mRepeatingLastFrame;
            mRepeatingLastFrame = NO_IN_FLIGHT_REPEATING_FRAMES;
            mLock.notifyAll();
            return last;
        }
    }

    @Override
    public long flush() {
        synchronized (mLock) {
            clearRepeatingLocked();
            mRepeatingLastFrame = NO_IN_FLIGHT_REPEATING_FRAMES;
            // Queued work is still admitted and must receive a terminal callback.
            // Post while holding the selection lock (enqueue only, never app code)
            // so a competing producer cannot start a frame after its flush error.
            if (mActive != null) {
                mActive.callbacks.onDeviceError(captureFailure(mActive),
                        extras(mActive.request.requestId, mActive.subsequenceId, mActive.frameNumber));
                // A native read may still own this frame. Only its producer seals it.
            }
            for (Frame frame : mQueue) {
                frame.callbacks.onDeviceError(ICameraDeviceCallbacks.ERROR_CAMERA_REQUEST,
                        extras(frame.request.requestId, frame.subsequenceId, frame.frameNumber));
                frame.callbacks.close();
            }
            mQueue.clear();
            mLock.notifyAll();
            return mNextFrameNumber - 1;
        }
    }

    @Override
    public void waitUntilIdle() {
        synchronized (mLock) {
            if (mRepeating != null) {
                throw new ServiceSpecificException(ICameraService.ERROR_INVALID_OPERATION,
                        "a repeating request is active");
            }
            long deadline = SystemClock.uptimeMillis() + 10_000;
            while ((!mQueue.isEmpty() || mBusy) && !mDisconnected) {
                long left = deadline - SystemClock.uptimeMillis();
                if (left <= 0) {
                    throw new ServiceSpecificException(ICameraService.ERROR_INVALID_OPERATION,
                            "timed out waiting for the camera to be idle");
                }
                try {
                    mLock.wait(left);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return;
                }
            }
        }
    }

    @Override
    public void disconnect() {
        disconnect(ICameraDeviceCallbacks.ERROR_CAMERA_INVALID_ERROR, true);
    }

    /** The bound on a disconnect's wait for a device open under way, as LegacyCamera's. */
    private static final long DISCONNECT_OPEN_WAIT_MS = 5_000;

    /**
     * Called by a disconnect with mLock held. An open already under way cannot be cancelled
     * inside Media Foundation: wait for it, at most {@code waitMs}, so the device it opens is
     * closed before camera access is finished. Past the bound the disconnect proceeds (a hung
     * driver must not hold the app's close); the open still sees mDisconnected and closes its
     * device when it returns, but after camera access was finished. That case is logged and
     * returns false.
     */
    private boolean awaitOpenLocked(Thread capture, long waitMs) {
        long deadline = SystemClock.uptimeMillis() + waitMs;
        while (mOpening && capture != Thread.currentThread()) {
            long left = deadline - SystemClock.uptimeMillis();
            if (left <= 0) {
                CameraService.log("disconnect " + mCameraId + ": a device open did not finish in "
                        + waitMs + " ms; it closes the device when it returns");
                return false;
            }
            try {
                mLock.wait(left);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return false;
            }
        }
        return true;
    }

    private void disconnect(int error, boolean waitForCapture) {
        Thread thread;
        synchronized (mLock) {
            if (mDisconnected) return;
            mDisconnected = true;
            if (error != ICameraDeviceCallbacks.ERROR_CAMERA_INVALID_ERROR) {
                mCallbackQueue.deviceError(error, extras(-1, 0, -1));
            }
            flush();
            thread = mThread;
            mLock.notifyAll();
            awaitOpenLocked(thread, DISCONNECT_OPEN_WAIT_MS);
        }
        mCallbackQueue.close();
        if (waitForCapture && thread != null && thread != Thread.currentThread()) {
            // Finish OP_CAMERA only after the capture thread has stopped using the camera.
            try {
                thread.join(5000);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
        mService.closed(mCameraId, this);
        CameraService.log("disconnect " + mCameraId);
    }

    /** Another client opened this camera. */
    void evicted() {
        disconnect(ICameraDeviceCallbacks.ERROR_CAMERA_DISCONNECTED, true);
    }

    /** Policy changes retire the client without waiting on an in-flight native read. */
    void disabled() {
        disconnect(ICameraDeviceCallbacks.ERROR_CAMERA_DISABLED, false);
    }

    private void checkConnected() {
        synchronized (mLock) {
            if (mDisconnected) {
                throw new ServiceSpecificException(ICameraService.ERROR_DISCONNECTED,
                        "camera " + mCameraId + " is disconnected");
            }
        }
    }

    // --- the capture thread --------------------------------------------------------------------

    private void startThreadLocked() {
        if (mThread != null) return;
        // Even a native configuration/open/read that outlives disconnect remains
        // charged to the finite per-process owner budget until its thread exits.
        mProducerLifetime = mCallbackQueue.retain(0);
        if (mProducerLifetime == null) {
            throw new ServiceSpecificException(ICameraService.ERROR_DISCONNECTED,
                    "camera " + mCameraId + " is disconnected");
        }
        mThread = new Thread(this::captureLoop, "camera-" + mCameraId);
        mThread.setDaemon(true);
        mThread.start();
    }

    /** The next frame to make, or null when disconnected; reports idleness. */
    private Frame next() {
        for (;;) {
            boolean openWanted;
            synchronized (mLock) {
                mActive = null;
                mBusy = false;
                mLock.notifyAll();
                if (mDisconnected) return null;
                if (!mOpenWanted && mQueue.isEmpty() && mRepeating == null) {
                    if (!mIdleReported && mCallbackQueue.idle()) mIdleReported = true;
                    try { mLock.wait(); }
                    catch (InterruptedException e) { return null; }
                    continue;
                }
                openWanted = mOpenWanted;
                if (!openWanted) {
                    Frame frame = mQueue.poll();
                    if (frame == null) {
                        Request request = mRepeating[mRepeatingIndex];
                        CameraCallbacks.FrameCallbacks[] credit = mCallbackQueue.reserve(
                                new long[] {request.frameBytes});
                        if (credit == null) {
                            // Object.wait releases mLock: cancel/flush/disconnect and
                            // reentrant submissions never depend on the blocked client.
                            try { mLock.wait(); }
                            catch (InterruptedException e) { return null; }
                            continue;
                        }
                        frame = new Frame(request, mRepeatingIndex, mNextFrameNumber++, credit[0]);
                        mRepeatingIndex = (mRepeatingIndex + 1) % mRepeating.length;
                        mRepeatingLastFrame = frame.frameNumber;
                    }
                    mBusy = true;
                    mActive = frame;
                    return frame;
                }
                mBusy = true;
            }
            openForConfiguration();
            synchronized (mLock) {
                mOpenWanted = false;
                mLock.notifyAll();
            }
        }
    }

    private void captureLoop() {
        try {
            captureFrames();
        } finally {
            // The capture thread alone owns the native handle. A blocked native
            // read may outlive disconnect's bounded join; never free it under that
            // read, or miss a handle opened after disconnect began.
            WindowsCamera.Capture capture = mCapture;
            mCapture = null;
            try {
                if (capture != null) capture.close();
            } finally {
                mProducerLifetime.close();
                // A failed configuration or native adapter must not strand
                // admitted frames if the capture worker exits unexpectedly.
                disconnect();
            }
        }
    }

    private void captureFrames() {
        CaptureTiming timing = "1".equals(System.getenv("GESHER_MEDIA_TRACE_RECORD"))
                ? new CaptureTiming() : null;
        byte[] nv12 = null;
        Frame f;
        while ((f = next(timing)) != null) {
            try {
                if (f.callbacks.terminal()) continue;
                if (mCapture == null) {
                    try {
                        open(configuredSize());
                    } catch (WindowsCamera.OpenException e) {
                        CameraService.log(e.getMessage());
                        fail(f, ICameraDeviceCallbacks.ERROR_CAMERA_DEVICE);
                        if (timing != null) { ++timing.readErrors; timing.end(); }
                        continue;
                    }
                }
                applyRequestedRate(f);
                if (nv12 == null || nv12.length < mCapture.width * mCapture.height * 3 / 2) {
                    nv12 = new byte[mCapture.width * mCapture.height * 3 / 2];
                }
                if (timing != null) timing.advance(CaptureTiming.READ);
                int hr = mCapture.read(nv12);
                long timestamp = SystemClock.elapsedRealtimeNanos();
                if (timing != null) timing.advance(CaptureTiming.STARTED);
                if (hr < 0) {
                    CameraService.log(String.format("reading camera %s: HRESULT 0x%08X", mCameraId,
                            hr));
                    fail(f, ICameraDeviceCallbacks.ERROR_CAMERA_DEVICE);
                    if (timing != null) { ++timing.readErrors; timing.end(); }
                    continue;
                }
                synchronized (mLock) {
                    if (f.callbacks.terminal()) continue;
                    f.imageCaptured = true;
                }
                CaptureResultExtras extras = extras(f.request.requestId, f.subsequenceId,
                        f.frameNumber);
                try {
                    f.callbacks.onCaptureStarted(extras, timestamp);
                    if (timing != null) timing.advance(CaptureTiming.DELIVERY);
                    for (Target target : f.request.targets) {
                        if (f.callbacks.terminal()) break;
                        byte[] jpeg = null;
                        if (target.format == CameraService.HAL_BLOB) {
                            Byte quality = f.request.settings.get(CaptureRequest.JPEG_QUALITY);
                            jpeg = CameraFrames.jpeg(nv12, mCapture.width, mCapture.height,
                                    target.size.getWidth(), target.size.getHeight(),
                                    quality != null ? quality & 0xff : 95);
                        }
                        if (f.callbacks.terminal()) break;
                        if (timing != null) ++timing.deliveries;
                        int delivered = CameraFrames.deliver(target.surface, nv12, mCapture.width,
                                mCapture.height, timestamp, jpeg);
                        if (delivered != CameraFrames.OK) {
                            if (timing != null) ++timing.deliveryErrors;
                            CameraService.log("frame " + f.frameNumber + ": stream "
                                    + target.streamId + " (format 0x"
                                    + Integer.toHexString(target.format) + ") took no frame"
                                    + (target.format == CameraService.HAL_BLOB ? ", JPEG "
                                    + (jpeg == null ? "none" : jpeg.length + " bytes") : ""));
                            f.callbacks.onDeviceError(ICameraDeviceCallbacks.ERROR_CAMERA_BUFFER,
                                    extras(f.request.requestId, f.subsequenceId, f.frameNumber,
                                            target.streamId));
                        }
                    }
                    if (f.callbacks.terminal()) continue;
                    if (timing != null) timing.advance(CaptureTiming.METADATA);
                    int af = autoFocusFrame(f.request.settings, nv12);
                    CameraMetadataNative result = result(f.request.settings, timestamp,
                            af & AF_STATE_MASK, (af & AF_LENS_MOVING) != 0,
                            mCapture.frameDurationNs);
                    if (timing != null) timing.advance(CaptureTiming.RESULT);
                    f.callbacks.onResultReceived(CameraMetadataInfo.metadata(result), extras,
                            new PhysicalCaptureResultInfo[0]);
                    if (timing != null) timing.advance(CaptureTiming.TAIL);
                } catch (RuntimeException e) {
                    if (timing != null) ++timing.callbackErrors;
                    CameraService.log("frame " + f.frameNumber + " of camera " + mCameraId
                            + " failed: " + e);
                } finally {
                    if (timing != null) timing.end();
                }
            } catch (RuntimeException e) {
                CameraService.log("camera " + mCameraId + " capture failed: " + e);
            } finally {
                // A delivery/metadata exception still completes the admitted frame.
                if (!f.callbacks.terminal()) {
                    f.callbacks.onDeviceError(captureFailure(f),
                            extras(f.request.requestId, f.subsequenceId, f.frameNumber));
                }
                f.callbacks.close();
            }
        }
        if (timing != null) timing.log(mCameraId);
    }

    private Frame next(CaptureTiming timing) {
        if (timing == null) return next();
        long before = System.nanoTime();
        Frame frame = next();
        if (frame != null) timing.begin(before);
        else timing.idleTailNs += System.nanoTime() - before;
        return frame;
    }

    /**
     * The largest configured stream size (640x480 with none), JPEG included: the session's
     * mode. As AOSP's external camera HAL configures its device once per session at the
     * mode covering the largest configured stream, every request of the session runs at
     * that mode's rate; other streams get its frames scaled. Switching modes per request
     * would reopen the device (seconds on a webcam, with exposure and focus starting over).
     */
    private Size configuredSize() {
        int w = 640, h = 480;
        long area = 0;
        synchronized (mLock) {
            for (Stream s : mStreams.values()) {
                long a = (long) s.size.getWidth() * s.size.getHeight();
                if (a > area) {
                    area = a;
                    w = s.size.getWidth();
                    h = s.size.getHeight();
                }
            }
        }
        return new Size(w, h);
    }

    /**
     * On the capture thread, for endConfigure: opens the device at the configured size,
     * or reopens it when a new configuration needs another size. A failure is logged;
     * the next request retries the open and reports the error.
     */
    private void openForConfiguration() {
        Size size = configuredSize();
        if (mCapture != null) {
            if (size.equals(mCaptureFor)) return;
            WindowsCamera.Capture old = mCapture;
            mCapture = null;
            mCaptureFor = null;
            stopAutoFocus();
            old.close();
        }
        try {
            open(size);
        } catch (WindowsCamera.OpenException | ServiceSpecificException e) {
            CameraService.log(e.getMessage());
        }
    }

    /** Opens the device at its offered size nearest to {@code size}, as mCapture. */
    private void open(Size size) throws WindowsCamera.OpenException {
        long start = SystemClock.elapsedRealtime();
        final boolean trace = "1".equals(System.getenv("GESHER_MEDIA_TRACE_RECORD"));
        if (trace) CameraService.log("open phase trace: access-begin");
        if (!mService.startCapture(mCameraId, this)) {
            disabled();
            throw new ServiceSpecificException(ICameraService.ERROR_DISABLED,
                    "camera access no longer allowed");
        }
        synchronized (mLock) {
            if (mDisconnected) {
                mService.captureFailedToOpen(mCameraId, this);
                throw new ServiceSpecificException(ICameraService.ERROR_DISABLED, "camera disconnected");
            }
            mOpening = true;
        }
        WindowsCamera.Capture capture = null;
        boolean disconnected;
        try {
            if (trace) CameraService.log("open phase trace: source-begin");
            capture = CameraImageSource.open(mDevice.id, size.getWidth(), size.getHeight(), mSourceChoice, mAttributionTag);
            if (trace) CameraService.log("open phase trace: source-complete");
        } catch (WindowsCamera.OpenException | RuntimeException | Error e) {
            mService.captureFailedToOpen(mCameraId, this);
            throw e;
        } finally {
            synchronized (mLock) {
                disconnected = mDisconnected;
            }
            // A disconnect during the open: close the device before the disconnect proceeds.
            // The open ends whether or not the close succeeds, so a disconnect never waits
            // for an open that is over.
            try {
                if (disconnected && capture != null) capture.close();
            } finally {
                synchronized (mLock) {
                    mOpening = false;
                    mLock.notifyAll();
                }
            }
        }
        if (disconnected) {
            mService.captureFailedToOpen(mCameraId, this);
            throw new ServiceSpecificException(ICameraService.ERROR_DISABLED, "camera disconnected");
        }
        mCapture = capture;
        mCaptureFor = size;
        mRateRequested = 0;
        mRateFailed = 0;
        startAutoFocus(capture);
        CameraService.log("camera " + mCameraId + " (" + mDevice.name + ") capturing at "
                + capture.width + "x" + capture.height + ", frame duration "
                + (capture.frameDurationNs > 0 ? capture.frameDurationNs + " ns" : "unknown")
                + " (opened in " + (SystemClock.elapsedRealtime() - start) + " ms)");
    }

    /**
     * Follows the request's CONTROL_AE_TARGET_FPS_RANGE as AOSP's external camera HAL does:
     * when its maximum changes, the device switches, at the session's size, to the native
     * type whose rate is the fastest not above it (frames in flight were already delivered:
     * this runs between reads on the capture thread). Only a change of the range switches;
     * a rate the size cannot reach is logged and the slowest one is used.
     */
    private void applyRequestedRate(Frame f) {
        Range<Integer> range = f.request.settings.get(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE);
        if (range == null || range.getUpper() == null) return;
        int max = range.getUpper();
        if (max <= 0 || max == mRateRequested) return;
        int hr = mCapture.setFrameRate(max);
        if (hr == E_NOTIMPL) {
            // Nothing to choose (the test capture without Media Foundation).
            mRateRequested = max;
            return;
        }
        if (hr < 0) {
            // The device kept (or went back to) its previous rate; the next frame retries.
            if (mRateFailed != max) {
                mRateFailed = max;
                CameraService.log(String.format("camera %s: selecting %d fps: HRESULT 0x%08X",
                        mCameraId, max, hr));
            }
            return;
        }
        mRateRequested = max;
        mRateFailed = 0;
        if (hr == 1) {
            CameraService.log("camera " + mCameraId + ": no rate at or below " + max
                    + " fps at " + mCapture.width + "x" + mCapture.height + "; frame duration "
                    + mCapture.frameDurationNs + " ns");
        }
    }

    private static int captureFailure(Frame frame) {
        // CameraDeviceImpl uses only RESULT errors to allow buffers on a
        // failed capture. A REQUEST error promises that none are available.
        return frame.imageCaptured ? ICameraDeviceCallbacks.ERROR_CAMERA_RESULT
                : ICameraDeviceCallbacks.ERROR_CAMERA_REQUEST;
    }

    private void fail(Frame f, int error) {
        f.callbacks.onDeviceError(error, extras(f.request.requestId, f.subsequenceId,
                f.frameNumber));
        synchronized (mLock) {
            if (error == ICameraDeviceCallbacks.ERROR_CAMERA_DEVICE && mRepeating != null
                    && f.request.requestId == mRepeatingId) {
                long last = mRepeatingLastFrame;
                int id = mRepeatingId;
                clearRepeatingLocked();
                f.callbacks.onRepeatingRequestError(last, id);
            }
        }
    }

    static CaptureResultExtras extras(int requestId, int subsequenceId, long frameNumber) {
        return extras(requestId, subsequenceId, frameNumber, -1);
    }

    static CaptureResultExtras extras(int requestId, int subsequenceId, long frameNumber,
            int errorStreamId) {
        return new CaptureResultExtras(requestId, subsequenceId, 0 /* afTriggerId */,
                0 /* precaptureTriggerId */, frameNumber, 1 /* partialResultCount */,
                errorStreamId, null, frameNumber /* lastCompletedRegularFrameNumber */,
                -1 /* lastCompletedReprocessFrameNumber */, -1 /* lastCompletedZslFrameNumber */,
                false, 0);
    }

    /** {@link #autoFocusFrame}'s answer: the CONTROL_AF_STATE bits, and the lens moving. */
    private static final int AF_STATE_MASK = 0xff, AF_LENS_MOVING = 0x100;

    /** A new source starts the AF state machine again (mode applied on the next frame). */
    private void startAutoFocus(WindowsCamera.Capture capture) {
        // A selected image (CameraImageSource) has no lens: as a fixed-focus camera.
        mAutoFocus = mDevice.autofocus && !capture.isFrame()
                ? new CameraAutoFocus(CameraAutoFocus.lensOf(capture, mCameraId)) : null;
    }

    private void stopAutoFocus() {
        mAutoFocus = null;
    }

    /**
     * One frame through the AF state machine for the request's AF mode and trigger: the
     * CONTROL_AF_STATE, with {@link #AF_LENS_MOVING} while the lens moves. INACTIVE and
     * stationary for a fixed-focus camera.
     */
    private int autoFocusFrame(CameraMetadataNative settings, byte[] nv12) {
        if (mAutoFocus == null) return CameraMetadata.CONTROL_AF_STATE_INACTIVE;
        Integer afMode = settings.get(CaptureRequest.CONTROL_AF_MODE);
        Integer trigger = settings.get(CaptureRequest.CONTROL_AF_TRIGGER);
        int state = mAutoFocus.frame(
                afMode != null ? afMode : CameraMetadata.CONTROL_AF_MODE_OFF,
                trigger != null ? trigger : CameraMetadata.CONTROL_AF_TRIGGER_IDLE,
                SystemClock.uptimeMillis(),
                CameraAutoFocus.sharpness(nv12, mCapture.width, mCapture.height));
        return state | (mAutoFocus.lensMoving() ? AF_LENS_MOVING : 0);
    }

    /** The result of a frame of a fixed-focus camera (AF INACTIVE, the lens stationary). */
    static CameraMetadataNative result(CameraMetadataNative settings, long timestamp) {
        return result(settings, timestamp, CameraMetadata.CONTROL_AF_STATE_INACTIVE, false);
    }

    /** The result of a frame: the request's settings and what the camera did. */
    static CameraMetadataNative result(CameraMetadataNative settings, long timestamp,
            int afState, boolean lensMoving) {
        return result(settings, timestamp, afState, lensMoving, 0);
    }

    /**
     * The result of a frame captured at {@code frameDurationNs} (the rate the device was
     * configured at; 0 when Windows states none: the nominal 30 a second). No exposure
     * time is reported: Windows does not report a webcam's (nor does AOSP's external
     * camera HAL).
     */
    static CameraMetadataNative result(CameraMetadataNative settings, long timestamp,
            int afState, boolean lensMoving, long frameDurationNs) {
        long frame = frameDurationNs > 0 ? frameDurationNs : CameraService.FRAME_DURATION_NS;
        CameraMetadataNative m = new CameraMetadataNative(settings);
        m.set(CaptureResult.SENSOR_TIMESTAMP, timestamp);
        m.set(CaptureResult.SENSOR_FRAME_DURATION, frame);
        m.set(CaptureResult.REQUEST_PIPELINE_DEPTH, (byte) 1);
        m.set(CaptureResult.CONTROL_AE_STATE, CameraMetadata.CONTROL_AE_STATE_CONVERGED);
        m.set(CaptureResult.CONTROL_AF_STATE, afState);
        m.set(CaptureResult.CONTROL_AWB_STATE, CameraMetadata.CONTROL_AWB_STATE_CONVERGED);
        m.set(CaptureResult.FLASH_STATE, CameraMetadata.FLASH_STATE_UNAVAILABLE);
        m.set(CaptureResult.LENS_STATE, lensMoving ? CameraMetadata.LENS_STATE_MOVING
                : CameraMetadata.LENS_STATE_STATIONARY);
        return m;
    }
}
