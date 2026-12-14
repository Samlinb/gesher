/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.hardware.Camera;
import android.util.Size;
import android.view.Surface;

import java.util.List;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/** Complete production legacy session/preview/still lifecycle over declared host boundaries. */
public final class LegacyCameraImagePickerHost {
    private static int checks;
    private static final BlockingQueue<byte[]> frames = new LinkedBlockingQueue<>();
    private static final BlockingQueue<byte[]> pictures = new LinkedBlockingQueue<>();

    private static void check(boolean value, String message) {
        if (!value) throw new AssertionError(message);
        ++checks;
    }

    private static byte[] next(BlockingQueue<byte[]> queue) throws Exception {
        byte[] frame = queue.poll(5, TimeUnit.SECONDS);
        if (frame == null) throw new AssertionError("no frame delivered");
        return frame;
    }

    private static void await(CountDownLatch latch) {
        try {
            if (!latch.await(5, TimeUnit.SECONDS)) throw new AssertionError("picker latch timed out");
        } catch (InterruptedException e) {
            throw new AssertionError(e);
        }
    }

    private static final class Picker implements CameraImageSource.Host {
        int asked;
        Camera camera;
        volatile CameraImageSource.Selection next = image(20);
        volatile Runnable onChoose;

        @Override public boolean enabled() { return true; }
        @Override public CameraImageSource.Selection choose(String id, boolean physical) {
            ++asked;
            check(!LegacyCamera.previewEnabled(camera), "old image is retired before choosing the next");
            Runnable action = onChoose;
            if (action != null) action.run();
            return next;
        }
    }

    private static CameraImageSource.Selection image(int marker) {
        return new CameraImageSource.Selection(CameraImageSource.Selection.IMAGE,
                new byte[] {(byte) marker});
    }

    private static Camera open(Picker picker, String deviceId) throws Exception {
        CameraService.inventory = List.of(new WindowsCamera.Device(deviceId,
                "host selected-image source", List.of(new Size(16, 16), new Size(32, 32)), true, false));
        Camera camera = new Camera();
        picker.camera = camera;
        check(LegacyCamera.setup(camera, new java.lang.ref.WeakReference<>(camera), 0) == 0, "open succeeds");
        LegacyCamera.getParameters(camera);
        LegacyCamera.setPreviewSurface(camera, new Surface());
        return camera;
    }

    private static void cycles(String deviceId) throws Exception {
        Picker picker = new Picker();
        CameraImageSource.sHost = picker;
        Camera camera = open(picker, deviceId);
        try {
            check(picker.asked == 0, "probing the camera does not ask for a file");
            frames.clear();
            LegacyCamera.startPreview(camera);
            byte[] front = next(frames);
            check(picker.asked == 1, "first preview asks once");
            for (int i = 0; i < 3; ++i) next(frames);
            check(picker.asked == 1, "individual frames do not ask again");

            picker.next = image(220);
            // The scanner may explicitly start the next side on the same live Camera.
            LegacyCamera.startPreview(camera);
            frames.clear();
            byte[] back = next(frames);
            check(picker.asked == 2, "another explicit start selects the second side");
            check(front[0] != back[0], "the app receives the second image, not the cached first frame");

            LegacyCamera.setParameters(camera, "picture-size=32x32");
            LegacyCamera.takePicture(camera, 0x100);
            byte[] picture = next(pictures);
            check(picture.length == 32 * 32 * 3 / 2 && picture[0] == back[0],
                    "picture-size reopen captures the previewed image");
            check(picker.asked == 2, "taking the picture does not ask for another file");

            picker.next = image(20);
            LegacyCamera.startPreview(camera);
            frames.clear();
            check(next(frames)[0] == front[0] && picker.asked == 3,
                    "a preview after a still capture can choose another image");

            LegacyCamera.stopPreview(camera);
            LegacyCamera.stopPreview(camera);
            picker.next = image(220);
            LegacyCamera.startPreview(camera);
            frames.clear();
            check(next(frames)[0] == back[0] && picker.asked == 4,
                    "stop/start without release also replaces the image");

            picker.next = CameraImageSource.Selection.NONE;
            boolean cancelled = false;
            try { LegacyCamera.startPreview(camera); }
            catch (RuntimeException expected) { cancelled = true; }
            check(cancelled && !LegacyCamera.previewEnabled(camera),
                    "cancelling the next selection stops instead of replaying the old image");
            check(!CameraService.lastAccess.active, "cancelling finishes camera AppOps");
            picker.next = image(20);
            LegacyCamera.startPreview(camera);
            frames.clear();
            check(next(frames)[0] == front[0] && picker.asked == 6,
                    "explicit retry after a cancel asks again");

            LegacyCamera.stopPreview(camera);
            CameraService.granted = false;
            boolean denied = false;
            try { LegacyCamera.startPreview(camera); }
            catch (RuntimeException expected) { denied = true; }
            finally { CameraService.granted = true; }
            check(denied && picker.asked == 6 && !LegacyCamera.previewEnabled(camera),
                    "camera permission denial does not open a picker or replay cached frames");
        } finally {
            LegacyCamera.release(camera);
        }
        check(CameraService.lastAccess.closed, "release closes camera access");
    }

    private static void pendingSelection(boolean release) throws Exception {
        Picker picker = new Picker();
        CameraImageSource.sHost = picker;
        Camera camera = open(picker, CameraImageSource.DEVICE_ID);
        LegacyCamera.startPreview(camera);
        next(frames);
        CountDownLatch choosing = new CountDownLatch(1), answer = new CountDownLatch(1);
        picker.onChoose = () -> { choosing.countDown(); await(answer); };
        AtomicReference<Throwable> failure = new AtomicReference<>();
        CountDownLatch retiring = new CountDownLatch(1);
        Thread retire = new Thread(() -> {
            retiring.countDown();
            LegacyCamera.release(camera);
        });
        Thread restart = new Thread(() -> {
            try { LegacyCamera.startPreview(camera); }
            catch (Throwable e) { failure.set(e); }
        });
        restart.start();
        try {
            await(choosing);
            frames.clear();
            check(frames.poll(150, TimeUnit.MILLISECONDS) == null,
                    "no old image frames arrive while the second picker is open");
            LegacyCamera.startPreview(camera);
            check(picker.asked == 2, "concurrent starts do not open duplicate pickers");
            if (release) {
                retire.start();
                await(retiring);
                // release marks the session retired before waiting for this open.
                long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5);
                boolean removed = false;
                while (System.nanoTime() < deadline) {
                    // A release removes the public session before awaiting an in-flight open.
                    try { LegacyCamera.previewEnabled(camera); }
                    catch (RuntimeException expected) { removed = true; break; }
                    Thread.sleep(1);
                }
                check(removed, "release retires the session while the picker is pending");
            } else {
                LegacyCamera.stopPreview(camera);
            }
        } finally {
            answer.countDown();
            restart.join(5000);
            if (release) retire.join(5000);
            else LegacyCamera.release(camera);
        }
        check(!restart.isAlive() && failure.get() instanceof RuntimeException,
                "stop/release during the picker prevents a late preview from starting");
        check(CameraService.lastAccess.closed && !CameraService.lastAccess.active,
                "pending selection releases its camera access and AppOps");
    }

    private static android.os.Handler.Event event(Camera camera) throws Exception {
        android.os.Handler.Event event = camera.handlerForTest().pending.poll(5, TimeUnit.SECONDS);
        if (event == null) throw new AssertionError("no Camera Handler event queued");
        return event;
    }

    private static void dispatch(Camera camera) throws Exception {
        android.os.Handler.Event event = event(camera);
        if (event.value() instanceof Runnable) ((Runnable) event.value()).run();
        else if (Camera.events != null) Camera.events.accept(event.what(), event.value());
    }

    private static void queuedCallbacks(boolean manual) throws Exception {
        Picker picker = new Picker();
        CameraImageSource.sHost = picker;
        Camera camera = open(picker, CameraImageSource.DEVICE_ID);
        android.os.Handler handler = camera.handlerForTest();
        handler.queue = true;
        BlockingQueue<byte[]> callbacks = new LinkedBlockingQueue<>();
        java.util.concurrent.atomic.AtomicInteger unrelated = new java.util.concurrent.atomic.AtomicInteger();
        Camera.events = (what, value) -> {
            if (what == 0x10) callbacks.offer((byte[]) value);
            else unrelated.incrementAndGet();
        };
        LegacyCamera.setHasPreviewCallback(camera, true, manual);
        byte[] buffer = new byte[16 * 16 * 3 / 2];
        if (manual) LegacyCamera.addCallbackBuffer(camera, buffer, 0x10);
        try {
            frames.clear();
            LegacyCamera.startPreview(camera);
            byte front = next(frames)[0];
            // Hold the first callback on the app's blocked event Looper.
            handler.pending.offer(event(camera));
            handler.send(0x04, "unrelated focus event");
            picker.next = image(220);
            LegacyCamera.startPreview(camera);
            frames.clear();
            byte back = next(frames)[0];
            check(front != back, "surface receives the second image");
            dispatch(camera); // Old preview runnable: drop, and return an unconsumed manual buffer.
            check(callbacks.isEmpty(), "queued front preview is not dispatched into the second scan");
            dispatch(camera); // Unrelated focus event.
            check(unrelated.get() == 1, "unrelated Camera Handler events are preserved");
            dispatch(camera); // Current image; manual mode had only the recycled old queued buffer.
            byte[] delivered = next(callbacks);
            check(delivered[0] == back, "first callback after selection contains the second image");
            if (manual) {
                check(delivered == buffer, "stale queued manual buffer is returned without allocating another");
                // The app now owns the buffer. A further selection must not steal it.
                picker.next = image(20);
                LegacyCamera.startPreview(camera);
                check(handler.pending.poll(150, TimeUnit.MILLISECONDS) == null,
                        "a delivered, app-held manual buffer is not reclaimed");
                LegacyCamera.addCallbackBuffer(camera, delivered, 0x10);
                dispatch(camera);
                delivered = next(callbacks);
                check(delivered == buffer && delivered[0] == front,
                        "explicitly returned app buffer delivers the next image");
            }

            if (manual) LegacyCamera.addCallbackBuffer(camera, delivered, 0x10);
            else LegacyCamera.setHasPreviewCallback(camera, true, false); // Framework acknowledgement.
            handler.pending.offer(event(camera));
            picker.next = CameraImageSource.Selection.NONE;
            try { LegacyCamera.startPreview(camera); throw new AssertionError("cancel must fail"); }
            catch (RuntimeException expected) {}
            dispatch(camera);
            check(callbacks.isEmpty(), "cancellation does not dispatch the queued old image");

            picker.next = image(220);
            LegacyCamera.startPreview(camera);
            dispatch(camera);
            delivered = next(callbacks);
            check(delivered[0] == back, "retry resumes callback delivery after cancellation");
            if (manual) {
                LegacyCamera.addCallbackBuffer(camera, delivered, 0x10);
                handler.pending.offer(event(camera));
                // Changing callback mode intentionally clears its buffer pool.
                LegacyCamera.setHasPreviewCallback(camera, false, false);
                LegacyCamera.setHasPreviewCallback(camera, true, true);
                picker.next = image(20);
                LegacyCamera.startPreview(camera);
                dispatch(camera); // Stale runnable from the retired callback mode.
                check(handler.pending.poll(150, TimeUnit.MILLISECONDS) == null && callbacks.isEmpty(),
                        "callback-mode reset does not resurrect an old manual buffer");
                LegacyCamera.addCallbackBuffer(camera, buffer, 0x10);
            } else {
                LegacyCamera.setHasPreviewCallback(camera, true, false);
            }
            handler.pending.offer(event(camera));
            LegacyCamera.release(camera);
            dispatch(camera);
            check(callbacks.isEmpty(), "release discards a pending image callback");
        } finally {
            try { LegacyCamera.release(camera); } catch (RuntimeException alreadyReleased) {}
        }
    }

    public static void main(String[] args) throws Exception {
        CameraFrames.delivered = frames::offer;
        Camera.events = (what, value) -> {
            if (what == 0x100) pictures.offer((byte[]) value);
        };
        cycles(CameraImageSource.DEVICE_ID);
        cycles("physical-camera-selected-as-image");
        pendingSelection(false);
        pendingSelection(true);
        queuedCallbacks(false);
        queuedCallbacks(true);
        System.out.println("Legacy camera image picker PASS: " + checks + " checks");
    }
}
