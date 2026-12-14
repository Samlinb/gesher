/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.BitmapRegionDecoder;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.media.ExifInterface;
import android.util.Size;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * The Control Center's camera image-picker setting ({@link CameraImageFallback}) on the
 * Camera and Camera2 side, in the app's process (docs/devices.md, "Choosing an image instead
 * of the camera"). While the setting is on:
 *
 * <ul>
 * <li>the camera list ends with {@link #DEVICE_ID}, a rear camera whose frames are an image
 *     the user selects with the Windows file picker when an app opens it;
 * <li>opening a PC camera asks the user once whether to use the camera or a selected image.
 * </ul>
 *
 * <p>The question and the file picker are the system server's ({@link CameraSourceService}):
 * the app's process neither reads the setting nor opens the PC's files itself, it receives
 * the selected image as a read-only descriptor. A client (one app's open of a camera, until
 * it closes it) keeps its answer across internal reopens and picture-size captures.
 * LegacyCamera starts a new choice for each explicit startPreview after an image was
 * selected, including when a scanner starts another side without closing the camera.
 * A cancelled question fails its opens rather than asking again on each frame.
 */
public final class CameraImageSource {
    /** The selected-image camera's id while the setting is on. */
    public static final String DEVICE_ID = "gesher-image-picker";
    static final int ERROR_CANCELLED = 0x800704C7;  // HRESULT_FROM_WIN32(ERROR_CANCELLED)
    /** The largest selected image read (bytes); a larger file is refused. */
    static final int MAX_IMAGE_BYTES = 32 * 1024 * 1024;

    /** What {@link CameraSourceService} answers; host tests replace it. */
    interface Host {
        /** Whether the setting is on (false when the service cannot be reached). */
        boolean enabled();

        /**
         * Asks the user for {@code cameraId}'s source: for a PC camera ({@code physical})
         * the camera or a selected image, for {@link #DEVICE_ID} an image.
         */
        Selection choose(String cameraId, boolean physical);

        /**
         * Asks the user for {@code cameraId}'s source with the app's requested camera frame
         * dimensions ({@code frameWidth} x {@code frameHeight}, or 0 if unknown) so the framing
         * preview matches the app's aspect ratio.
         */
        default Selection choose(String cameraId, boolean physical, int frameWidth, int frameHeight) {
            return choose(cameraId, physical);
        }
    }

    /** User-adjusted zoom and pan applied when fitting the selected image into the frame. */
    static final class Framing {
        static final float MIN_SCALE = 0.30f;
        static final float MAX_SCALE = 3.00f;
        static final float MIN_OFFSET = -1.0f;
        static final float MAX_OFFSET = 1.0f;
        static final Framing DEFAULT = new Framing(1.0f, 0.0f, 0.0f);

        final float scale;
        final float offsetX;
        final float offsetY;
        /**
         * The frame size the user framed the image in (the preview's), or 0 when unknown:
         * a frame of another size (a picture-size capture, another configured stream) shows
         * the same part of the image around the same point (see {@link #place}).
         */
        final int referenceWidth;
        final int referenceHeight;

        private Framing(float scale, float offsetX, float offsetY) {
            this(scale, offsetX, offsetY, 0, 0);
        }

        private Framing(float scale, float offsetX, float offsetY, int referenceWidth,
                int referenceHeight) {
            this.scale = scale;
            this.offsetX = offsetX;
            this.offsetY = offsetY;
            this.referenceWidth = referenceWidth;
            this.referenceHeight = referenceHeight;
        }

        /** This framing as chosen in a {@code width} x {@code height} frame. */
        Framing withReference(int width, int height) {
            if (this == DEFAULT || width <= 0 || height <= 0) return this;
            return new Framing(scale, offsetX, offsetY, width, height);
        }

        static Framing of(float scale, float offsetX, float offsetY) {
            float s = Float.isFinite(scale)
                    ? Math.max(MIN_SCALE, Math.min(MAX_SCALE, scale)) : 1.0f;
            float ox = Float.isFinite(offsetX)
                    ? Math.max(MIN_OFFSET, Math.min(MAX_OFFSET, offsetX)) : 0.0f;
            float oy = Float.isFinite(offsetY)
                    ? Math.max(MIN_OFFSET, Math.min(MAX_OFFSET, offsetY)) : 0.0f;
            if (s == 1.0f && ox == 0.0f && oy == 0.0f) return DEFAULT;
            return new Framing(s, ox, oy);
        }
    }

    /** The user's answer: the camera, a selected image (its file's bytes) or a cancel. */
    static final class Selection {
        static final int CAMERA = 0, IMAGE = 1, CANCELLED = 2;
        static final Selection USE_CAMERA = new Selection(CAMERA, null);
        static final Selection NONE = new Selection(CANCELLED, null);

        final int kind;
        final byte[] image;
        final Framing framing;

        Selection(int kind, byte[] image) {
            this(kind, image, Framing.DEFAULT);
        }

        Selection(int kind, byte[] image, Framing framing) {
            if ((kind == IMAGE) != (image != null)) throw new IllegalArgumentException("selection");
            this.kind = kind;
            this.image = image;
            this.framing = framing != null ? framing : Framing.DEFAULT;
        }
    }

    static volatile Host sHost = CameraSourceService.CLIENT;

    private CameraImageSource() {
    }

    /** Whether the setting is on, as the system server reads it. */
    static boolean enabled() {
        return sHost.enabled();
    }

    /** {@code physical} (the PC's cameras) and, when {@code enabled}, {@link #DEVICE_ID}. */
    static List<WindowsCamera.Device> withPicker(List<WindowsCamera.Device> physical,
            boolean enabled) {
        if (!enabled) return physical;
        List<WindowsCamera.Device> all = new ArrayList<>(physical.size() + 1);
        all.addAll(physical);
        // The sizes a selected image is offered at (4:3 and 16:9, largest first): an image
        // is scaled into the configured size, letterboxed when its shape differs.
        all.add(new WindowsCamera.Device(DEVICE_ID, "Gesher Image Picker", List.of(
                new Size(2592, 1944), new Size(1920, 1080), new Size(1280, 960),
                new Size(1280, 720), new Size(640, 480)), true, false));
        return Collections.unmodifiableList(all);
    }

    /** One client's answer, kept from its first open until it closes the camera. */
    public static final class Choice {
        private Selection mSelection;
        /** The selected image's last frame and its size (a picture or reopen reuses it). */
        private byte[] mFrame;
        private int mFrameWidth, mFrameHeight;

        synchronized Selection get() {
            return mSelection;
        }

        synchronized void set(Selection selection) {
            if (mSelection == null) mSelection = selection;
        }

        /** Whether the client's frames are a selected image (fixed focus, whatever the device). */
        synchronized boolean image() {
            return mSelection != null && mSelection.kind == Selection.IMAGE;
        }

        /**
         * Forgets a cancelled answer, so the app's next explicit start asks again (the
         * legacy startPreview: an app retries it; a Camera2 frame loop never resets).
         */
        synchronized void resetCancelled() {
            if (mSelection != null && mSelection.kind == Selection.CANCELLED) mSelection = null;
        }

        synchronized byte[] frame(int width, int height) {
            return mFrame != null && mFrameWidth == width && mFrameHeight == height ? mFrame : null;
        }

        synchronized void keepFrame(byte[] frame, int width, int height) {
            mFrame = frame;
            mFrameWidth = width;
            mFrameHeight = height;
        }
    }

    /**
     * Asks {@code choice}'s client for {@code id}'s source if it has not answered: call it
     * outside the client's locks, as the question waits for the user.
     */
    static Selection decide(String id, Choice choice) {
        return decide(id, choice, 0, 0);
    }

    static Selection decide(String id, Choice choice, int frameWidth, int frameHeight) {
        Selection selection = choice.get();
        if (selection != null) return selection;
        boolean picker = DEVICE_ID.equals(id);
        if (!picker && !enabled()) {
            selection = Selection.USE_CAMERA;
        } else {
            selection = sHost.choose(id, !picker, frameWidth, frameHeight);
            if (selection == null || (picker && selection.kind == Selection.CAMERA)) {
                selection = Selection.NONE;
            }
        }
        choice.set(selection);
        return choice.get();
    }

    /**
     * Opens {@code id} for {@code choice}'s client at the size nearest to {@code width} x
     * {@code height}: the PC camera, or the selected image scaled to that size.
     */
    static WindowsCamera.Capture open(String id, int width, int height, Choice choice)
            throws WindowsCamera.OpenException {
        return open(id, width, height, choice, null);
    }

    static WindowsCamera.Capture open(String id, int width, int height, Choice choice,
            String attributionTag) throws WindowsCamera.OpenException {
        Selection selection = decide(id, choice, width, height);
        switch (selection.kind) {
            case Selection.CAMERA:
                return WindowsCamera.open(id, width, height, attributionTag);
            case Selection.IMAGE: {
                int w = Math.max(2, width & ~1);
                int h = Math.max(2, height & ~1);
                try {
                    byte[] frame = choice.frame(w, h);
                    if (frame == null) {
                        frame = toNv12(selection.image, w, h, selection.framing);
                        choice.keepFrame(frame, w, h);
                    }
                    return WindowsCamera.Capture.ofFrame(frame, w, h);
                } catch (IOException | RuntimeException | OutOfMemoryError e) {
                    CameraService.log("camera " + id + ": the selected image: " + e);
                    throw new WindowsCamera.OpenException(id, 0x80004005);  // E_FAIL
                }
            }
            default:
                throw new WindowsCamera.OpenException(id, ERROR_CANCELLED);
        }
    }

    /**
     * {@code encoded} (a JPEG, PNG, BMP, WebP or GIF file's bytes), scaled with its aspect
     * kept and centred on black, as one NV12 frame of {@code width} x {@code height} (even).
     */
    static byte[] toNv12(byte[] encoded, int width, int height) throws IOException {
        return toNv12(encoded, width, height, Framing.DEFAULT);
    }

    /**
     * {@code encoded} framed with {@code framing} (zoom and pan relative to fit-to-frame) on
     * black, as one NV12 frame of {@code width} x {@code height} (even).
     */
    static byte[] toNv12(byte[] encoded, int width, int height, Framing framing)
            throws IOException {
        if (width <= 0 || height <= 0 || (width & 1) != 0 || (height & 1) != 0) {
            throw new IllegalArgumentException("NV12 dimensions must be positive and even: "
                    + width + "x" + height);
        }
        Framing f = framing != null ? framing : Framing.DEFAULT;
        BitmapFactory.Options bounds = new BitmapFactory.Options();
        bounds.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(encoded, 0, encoded.length, bounds);
        int storedWidth = bounds.outWidth;
        int storedHeight = bounds.outHeight;
        if (storedWidth <= 0 || storedHeight <= 0) {
            throw new IOException("not an image Android decodes");
        }
        // A phone's photo is often stored sideways with an EXIF orientation, which Windows
        // applies when it shows the file: so does the camera's frame.
        int tag = exifTag(encoded);
        boolean quarter = quarterTurn(tag);
        int sw = quarter ? storedHeight : storedWidth;  // as shown
        int sh = quarter ? storedWidth : storedHeight;
        float[] at = place(sw, sh, width, height, f);
        float scale = at[0];
        float left = at[1];
        float top = at[2];
        // Only the part of the image inside the frame is decoded, at the coarsest
        // power-of-two sample that still has an image pixel per frame pixel: a zoomed-in
        // framing of a large photo costs about what the frame needs, not the whole photo.
        float[] shown = visible(sw, sh, width, height, scale, left, top);
        Bitmap frame = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
        try {
            Canvas canvas = new Canvas(frame);
            canvas.drawColor(Color.BLACK);
            if (shown != null) {
                int[] stored = storedRect(tag, storedWidth, storedHeight, shown);
                float[] region = shownRect(tag, storedWidth, storedHeight, stored);
                Bitmap source = decodeRegion(encoded, stored, sampleFor(scale));
                if (source == null) throw new IOException("not an image Android decodes");
                Matrix orientation = exifOrientation(tag);
                if (orientation != null) {
                    Bitmap turned = Bitmap.createBitmap(source, 0, 0, source.getWidth(),
                            source.getHeight(), orientation, true);
                    if (turned != source) source.recycle();
                    source = turned;
                }
                try {
                    canvas.drawBitmap(source, null, new RectF(
                            left + region[0] * scale, top + region[1] * scale,
                            left + region[2] * scale, top + region[3] * scale),
                            new Paint(Paint.FILTER_BITMAP_FLAG));
                } finally {
                    source.recycle();
                }
            }
            int[] argb = new int[width * height];
            frame.getPixels(argb, 0, width, 0, 0, width, height);
            return argbToNv12(argb, width, height);
        } finally {
            frame.recycle();
        }
    }

    /**
     * Where an image shown at {@code sw} x {@code sh} lands in a {@code width} x
     * {@code height} frame under {@code f}: {scale (frame pixels per image pixel), left,
     * top}. The framing is resolved in its reference frame (the preview the user framed
     * in; this frame when unknown), its pan limited there so the image never leaves the
     * frame, and carried to this frame keeping the same image point at the centre and the
     * whole referenced view inside it.
     */
    static float[] place(int sw, int sh, int width, int height, Framing f) {
        boolean referenced = f.referenceWidth > 0 && f.referenceHeight > 0;
        float refW = referenced ? f.referenceWidth : width;
        float refH = referenced ? f.referenceHeight : height;
        float refScale = Math.min(refW / sw, refH / sh) * f.scale;
        float ox = clampPan(f.offsetX, sw * refScale / refW);
        float oy = clampPan(f.offsetY, sh * refScale / refH);
        // The image point at the reference frame's centre, in image pixels.
        float cx = sw / 2f - ox * refW / refScale;
        float cy = sh / 2f - oy * refH / refScale;
        float scale = refScale * Math.min(width / refW, height / refH);
        return new float[] {scale, width / 2f - cx * scale, height / 2f - cy * scale};
    }

    /**
     * {@code offset} (a fraction of the frame) limited so an image {@code extent} frames
     * wide stays in the frame: a larger image pans until its edge meets the frame's, a
     * smaller one until it touches the frame's edge.
     */
    static float clampPan(float offset, float extent) {
        if (!Float.isFinite(offset)) return 0f;
        float limit = Math.abs(extent - 1f) / 2f;
        return Math.max(-limit, Math.min(limit, offset));
    }

    /** The coarsest power-of-two sample with at least one image pixel per frame pixel. */
    static int sampleFor(float scale) {
        int sample = 1;
        while (sample < (1 << 20) && sample * 2 * scale <= 1f) sample *= 2;
        return sample;
    }

    /**
     * The part of the shown {@code sw} x {@code sh} image inside the frame, in shown image
     * pixels {left, top, right, bottom}, or null when none of it is.
     */
    static float[] visible(int sw, int sh, int width, int height, float scale, float left,
            float top) {
        float l = Math.max(0f, -left / scale);
        float t = Math.max(0f, -top / scale);
        float r = Math.min(sw, (width - left) / scale);
        float b = Math.min(sh, (height - top) / scale);
        return r > l && b > t ? new float[] {l, t, r, b} : null;
    }

    /**
     * The stored-image pixels {left, top, right, bottom} holding the shown rectangle
     * {@code shown} under EXIF orientation {@code tag}, widened to whole pixels.
     */
    static int[] storedRect(int tag, int storedWidth, int storedHeight, float[] shown) {
        float[] a = toStored(tag, storedWidth, storedHeight, shown[0], shown[1]);
        float[] b = toStored(tag, storedWidth, storedHeight, shown[2], shown[3]);
        int l = (int) Math.floor(Math.min(a[0], b[0]));
        int t = (int) Math.floor(Math.min(a[1], b[1]));
        int r = (int) Math.ceil(Math.max(a[0], b[0]));
        int bt = (int) Math.ceil(Math.max(a[1], b[1]));
        l = Math.max(0, Math.min(storedWidth - 1, l));
        t = Math.max(0, Math.min(storedHeight - 1, t));
        r = Math.max(l + 1, Math.min(storedWidth, r));
        bt = Math.max(t + 1, Math.min(storedHeight, bt));
        return new int[] {l, t, r, bt};
    }

    /** The shown rectangle {left, top, right, bottom} of stored pixels {@code stored}. */
    static float[] shownRect(int tag, int storedWidth, int storedHeight, int[] stored) {
        float[] a = toShown(tag, storedWidth, storedHeight, stored[0], stored[1]);
        float[] b = toShown(tag, storedWidth, storedHeight, stored[2], stored[3]);
        return new float[] {Math.min(a[0], b[0]), Math.min(a[1], b[1]),
                Math.max(a[0], b[0]), Math.max(a[1], b[1])};
    }

    /** A shown point's stored position (w x h the stored size), as exifOrientation turns it. */
    static float[] toStored(int tag, int w, int h, float x, float y) {
        switch (tag) {
            case ExifInterface.ORIENTATION_FLIP_HORIZONTAL: return new float[] {w - x, y};
            case ExifInterface.ORIENTATION_ROTATE_180: return new float[] {w - x, h - y};
            case ExifInterface.ORIENTATION_FLIP_VERTICAL: return new float[] {x, h - y};
            case ExifInterface.ORIENTATION_TRANSPOSE: return new float[] {y, x};
            case ExifInterface.ORIENTATION_ROTATE_90: return new float[] {y, h - x};
            case ExifInterface.ORIENTATION_TRANSVERSE: return new float[] {w - y, h - x};
            case ExifInterface.ORIENTATION_ROTATE_270: return new float[] {w - y, x};
            default: return new float[] {x, y};
        }
    }

    /** A stored point's shown position: the inverse of {@link #toStored}. */
    static float[] toShown(int tag, int w, int h, float x, float y) {
        switch (tag) {
            case ExifInterface.ORIENTATION_FLIP_HORIZONTAL: return new float[] {w - x, y};
            case ExifInterface.ORIENTATION_ROTATE_180: return new float[] {w - x, h - y};
            case ExifInterface.ORIENTATION_FLIP_VERTICAL: return new float[] {x, h - y};
            case ExifInterface.ORIENTATION_TRANSPOSE: return new float[] {y, x};
            case ExifInterface.ORIENTATION_ROTATE_90: return new float[] {h - y, x};
            case ExifInterface.ORIENTATION_TRANSVERSE: return new float[] {h - y, w - x};
            case ExifInterface.ORIENTATION_ROTATE_270: return new float[] {y, w - x};
            default: return new float[] {x, y};
        }
    }

    /**
     * Stored pixels {@code stored} of {@code encoded} at {@code sample}: a region decode
     * (JPEG, PNG, WebP), else the whole image at that sample, cropped.
     */
    @SuppressWarnings("deprecation")
    static Bitmap decodeRegion(byte[] encoded, int[] stored, int sample) {
        BitmapFactory.Options options = new BitmapFactory.Options();
        options.inSampleSize = sample;
        BitmapRegionDecoder decoder;
        try {
            decoder = BitmapRegionDecoder.newInstance(encoded, 0, encoded.length, false);
        } catch (IOException | RuntimeException e) {
            decoder = null;  // a format without region decoding (BMP, GIF): decode it whole
        }
        if (decoder != null) {
            try {
                Bitmap region = decoder.decodeRegion(
                        new Rect(stored[0], stored[1], stored[2], stored[3]), options);
                if (region != null) return region;
            } catch (RuntimeException e) {
                // decoded whole below
            } finally {
                decoder.recycle();
            }
        }
        options = new BitmapFactory.Options();
        options.inSampleSize = sample;
        Bitmap whole = BitmapFactory.decodeByteArray(encoded, 0, encoded.length, options);
        if (whole == null) return null;
        int s = Math.max(1, options.inSampleSize);
        int x = Math.max(0, Math.min(whole.getWidth() - 1, stored[0] / s));
        int y = Math.max(0, Math.min(whole.getHeight() - 1, stored[1] / s));
        int w = Math.max(1, Math.min(whole.getWidth() - x, (stored[2] - stored[0] + s - 1) / s));
        int h = Math.max(1, Math.min(whole.getHeight() - y, (stored[3] - stored[1] + s - 1) / s));
        if (x == 0 && y == 0 && w == whole.getWidth() && h == whole.getHeight()) return whole;
        Bitmap crop = Bitmap.createBitmap(whole, x, y, w, h);
        if (crop != whole) whole.recycle();
        return crop;
    }

    /** {@code encoded}'s EXIF orientation tag, {@code ORIENTATION_NORMAL} when it has none. */
    static int exifTag(byte[] encoded) {
        try {
            return new ExifInterface(new ByteArrayInputStream(encoded)).getAttributeInt(
                    ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL);
        } catch (IOException | RuntimeException e) {
            return ExifInterface.ORIENTATION_NORMAL;  // no EXIF (PNG, BMP...): as stored
        }
    }

    /** Whether orientation {@code tag} swaps the stored width and height. */
    static boolean quarterTurn(int tag) {
        return tag == ExifInterface.ORIENTATION_TRANSPOSE
                || tag == ExifInterface.ORIENTATION_ROTATE_90
                || tag == ExifInterface.ORIENTATION_TRANSVERSE
                || tag == ExifInterface.ORIENTATION_ROTATE_270;
    }

    /** The EXIF orientation's transform, or null when the image is stored upright. */
    static Matrix exifOrientation(byte[] encoded) {
        return exifOrientation(exifTag(encoded));
    }

    /** Orientation {@code tag}'s transform, or null for an upright image. */
    static Matrix exifOrientation(int tag) {
        Matrix m = new Matrix();
        switch (tag) {
            case ExifInterface.ORIENTATION_FLIP_HORIZONTAL: m.setScale(-1, 1); break;
            case ExifInterface.ORIENTATION_ROTATE_180: m.setRotate(180); break;
            case ExifInterface.ORIENTATION_FLIP_VERTICAL: m.setScale(1, -1); break;
            case ExifInterface.ORIENTATION_TRANSPOSE: m.setRotate(90); m.postScale(-1, 1); break;
            case ExifInterface.ORIENTATION_ROTATE_90: m.setRotate(90); break;
            case ExifInterface.ORIENTATION_TRANSVERSE: m.setRotate(-90); m.postScale(-1, 1); break;
            case ExifInterface.ORIENTATION_ROTATE_270: m.setRotate(-90); break;
            default: return null;
        }
        return m;
    }

    /**
     * BT.601 limited range, as the cameras' NV12 (CameraFrames converts it back); each
     * chroma sample is its 2x2 block's average.
     */
    static byte[] argbToNv12(int[] argb, int width, int height) {
        int ySize = width * height;
        byte[] nv12 = new byte[ySize * 3 / 2];
        for (int row = 0; row < height; row++) {
            int rowOffset = row * width;
            for (int col = 0; col < width; col++) {
                int px = argb[rowOffset + col];
                int r = (px >> 16) & 0xFF;
                int g = (px >> 8) & 0xFF;
                int b = px & 0xFF;
                nv12[rowOffset + col] = (byte) clamp(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
            }
        }
        for (int row = 0; row < height; row += 2) {
            int uvRowOffset = ySize + (row >> 1) * width;
            for (int col = 0; col < width; col += 2) {
                int r = 0, g = 0, b = 0;
                for (int dy = 0; dy < 2; dy++) {
                    for (int dx = 0; dx < 2; dx++) {
                        int px = argb[(row + dy) * width + col + dx];
                        r += (px >> 16) & 0xFF;
                        g += (px >> 8) & 0xFF;
                        b += px & 0xFF;
                    }
                }
                r = (r + 2) >> 2;
                g = (g + 2) >> 2;
                b = (b + 2) >> 2;
                nv12[uvRowOffset + col] = (byte) clamp(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
                nv12[uvRowOffset + col + 1] =
                        (byte) clamp(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
            }
        }
        return nv12;
    }

    private static int clamp(int value) {
        return value < 0 ? 0 : value > 255 ? 255 : value;
    }
}
