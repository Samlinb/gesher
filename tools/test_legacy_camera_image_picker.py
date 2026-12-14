#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Exercise whole LegacyCamera and the selected-image source across preview cycles.

Reuses the image-picker test's framework/graphics/Binder shims. Camera permission,
surface delivery and JPEG encoding are explicit host boundaries; session ownership,
preview/capture threads, source selection, frame caching and cleanup are production.
No Windows dialogs, real image codecs, Media Foundation or ART are exercised.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import tempfile

from test_camera_image_picker import PRODUCTION, ROOT, SHIMS


LEGACY_SHIMS = {
    'android/app/ActivityThread.java': '''package android.app;
public final class ActivityThread {
    public static String currentPackageName() { return "com.example.scan"; }
    public static Application currentApplication() { return null; }
}
''',
    'android/app/Application.java': '''package android.app;
public class Application { public String getAttributionTag() { return null; } }
''',
    'android/hardware/Camera.java': '''package android.hardware;
public final class Camera {
    public static final int CAMERA_ERROR_DISABLED = 3;
    public static java.util.function.BiConsumer<Integer, Object> events;
    private final android.os.Handler mEventHandler = new android.os.Handler();
    public android.os.Handler handlerForTest() { return mEventHandler; }
    public static void postEventFromNative(Object owner, int what, int a, int b, Object value) {
        Camera camera = (Camera) ((java.lang.ref.Reference<?>) owner).get();
        if (camera != null) camera.mEventHandler.send(what, value);
    }
    public static final class CameraInfo {
        public static final int CAMERA_FACING_BACK = 0, CAMERA_FACING_FRONT = 1;
        public int facing, orientation;
        public boolean canDisableShutterSound;
    }
}
''',
    'android/os/Handler.java': '''package android.os;
/** Host boundary for Camera's event queue; tests can block dispatch as the app's Looper does. */
public class Handler {
    public record Event(int what, Object value) {}
    public boolean queue;
    public final java.util.concurrent.BlockingQueue<Event> pending =
            new java.util.concurrent.LinkedBlockingQueue<>();
    public void send(int what, Object value) {
        if (queue) pending.offer(new Event(what, value));
        else if (android.hardware.Camera.events != null) android.hardware.Camera.events.accept(what, value);
    }
    public Message obtainMessage(int what, int a, int b, Object value) {
        return new Message(what, value);
    }
    public boolean post(Runnable action) {
        if (queue) pending.offer(new Event(0, action)); else action.run();
        return true;
    }
    public void handleMessage(Message message) {
        if (android.hardware.Camera.events != null)
            android.hardware.Camera.events.accept(message.what, message.obj);
    }
}
''',
    'android/os/Message.java': '''package android.os;
public final class Message {
    public final int what; public final Object obj;
    public Message(int what, Object value) { this.what = what; obj = value; }
    public void recycle() {}
}
''',
    'android/hardware/camera2/CameraMetadata.java': '''package android.hardware.camera2;
public class CameraMetadata {
    public static final int CONTROL_AF_TRIGGER_IDLE=0, CONTROL_AF_TRIGGER_START=1,
        CONTROL_AF_TRIGGER_CANCEL=2, CONTROL_AF_MODE_OFF=0, CONTROL_AF_MODE_AUTO=1,
        CONTROL_AF_MODE_CONTINUOUS_VIDEO=3, CONTROL_AF_MODE_CONTINUOUS_PICTURE=4,
        CONTROL_AF_STATE_FOCUSED_LOCKED=4, CONTROL_AF_STATE_NOT_FOCUSED_LOCKED=5;
}
''',
    'android/graphics/SurfaceTexture.java': 'package android.graphics; public class SurfaceTexture {}',
    'android/view/Surface.java': '''package android.view;
public class Surface {
    public Surface() {} public Surface(android.graphics.SurfaceTexture texture) {}
    public void release() {}
}
''',
    'com/gesher/server/CameraService.java': '''package com.gesher.server;
import java.util.List;
class CameraService {
    static final CameraService INSTANCE = new CameraService();
    static List<WindowsCamera.Device> inventory;
    static boolean granted = true;
    static CameraAccess lastAccess;
    static CameraService get() { return INSTANCE; }
    List<WindowsCamera.Device> devices() { return inventory; }
    static void log(String message) { System.out.println(message); }
    static int sensorOrientation(boolean rear) { return 0; }
    static boolean hasCameraPermission(String pkg) { return granted; }
    static CameraAccess newCameraAccess(String pkg, String tag) {
        return lastAccess = new CameraAccess();
    }
    static class CameraAccess {
        Runnable onRevoked;
        boolean closed, active;
        void watch() throws android.os.RemoteException {}
        boolean startCapture() { if (closed || !granted) return false; active = true; return true; }
        void finishCapture() { active = false; }
        void close() { active = false; closed = true; }
    }
}
''',
    'com/gesher/server/CameraAutoFocus.java': '''package com.gesher.server;
final class CameraAutoFocus {
    CameraAutoFocus(Object lens) { throw new AssertionError("selected image has no lens"); }
    static Object lensOf(WindowsCamera.Capture c, String name) { return null; }
    static boolean isAutofocusMode(int mode) { return mode != 0; }
    static double sharpness(byte[] frame, int w, int h) { return 0; }
    int frame(int mode, int trigger, long time, double sharpness) { return 0; }
}
''',
    'com/gesher/server/CameraFrames.java': '''package com.gesher.server;
class CameraFrames {
    static final int OK = 0;
    static volatile java.util.function.Consumer<byte[]> delivered;
    static int deliver(android.view.Surface s, byte[] frame, int w, int h, long time, byte[] jpeg) {
        java.util.function.Consumer<byte[]> listener = delivered;
        if (listener != null) listener.accept(frame.clone());
        return OK;
    }
    static byte[] nv21(byte[] frame, int w, int h, int tw, int th) { return frame.clone(); }
    static byte[] jpeg(byte[] frame, int w, int h, int tw, int th, int quality) { return frame.clone(); }
}
''',
}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path, required=True)
    parser.add_argument('--source-ref', help='Run the same regression against the prior production code')
    args = parser.parse_args()
    shims = {**SHIMS, **LEGACY_SHIMS}
    shims['android/os/Binder.java'] = shims['android/os/Binder.java'].replace(
        'public static volatile int callingPid;',
        'public static volatile int callingPid; public static long clearCallingIdentity() { return 0; }'
        ' public static void restoreCallingIdentity(long token) {}')
    # Give the graphics fixture two distinguishable images, without claiming to test codecs.
    shims['android/graphics/Bitmap.java'] = shims['android/graphics/Bitmap.java'].replace(
        'public void recycle() {}', 'public int firstPixel() { return pixels[0]; } public void recycle() {}')
    shims['android/graphics/BitmapRegionDecoder.java'] = shims[
        'android/graphics/BitmapRegionDecoder.java'].replace(
        'public static volatile boolean unsupported;',
        'private int color; public static volatile boolean unsupported;').replace(
        'return new BitmapRegionDecoder();',
        'BitmapRegionDecoder decoder = new BitmapRegionDecoder();'
        ' decoder.color = 0xFF000000 | (data[0] & 255) * 0x010101; return decoder;').replace(
        'return new Bitmap(w, h);', 'Bitmap result = new Bitmap(w, h); result.fill(color); return result;')
    shims['android/graphics/Canvas.java'] = shims['android/graphics/Canvas.java'].replace(
        'target.fill(0xFF336699);', 'target.fill(bitmap.firstPixel());')
    with tempfile.TemporaryDirectory(prefix='gesher-legacy-image-picker-') as temporary:
        work = Path(temporary)
        sources = []
        for relative, source in shims.items():
            path = work / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source, encoding='utf-8')
            sources.append(str(path))
        for path in [*PRODUCTION, ROOT / 'app/java/com/gesher/server/LegacyCamera.java',
                     ROOT / 'app/java/com/gesher/server/CameraImagePreviewEvents.java']:
            if args.source_ref and path.name in ('LegacyCamera.java', 'CameraImageSource.java'):
                source = subprocess.check_output(
                    ['git', 'show', args.source_ref + ':' + str(path.relative_to(ROOT))],
                    cwd=ROOT, text=True)
                path = work / path.name
                path.write_text(source, encoding='utf-8')
            sources.append(str(path))
        sources.append(str(ROOT / 'tests/java-performance/LegacyCameraImagePickerHost.java'))
        subprocess.run([str(args.java_home / 'bin/javac'), '-J-XX:-UsePerfData', '-encoding',
                        'UTF-8', '-d', str(work), *sources], check=True, timeout=300)
        subprocess.run([str(args.java_home / 'bin/java'), '-XX:-UsePerfData', '-Xmx64m', '-cp',
                        str(work), 'com.gesher.server.LegacyCameraImagePickerHost'],
                       check=True, timeout=90)


if __name__ == '__main__':
    main()
