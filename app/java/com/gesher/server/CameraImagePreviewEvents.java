/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.hardware.Camera;
import android.os.Handler;
import android.os.Message;

import java.lang.ref.Reference;
import java.lang.reflect.Field;
import java.util.function.BooleanSupplier;

/** Selected-image preview callbacks checked on Camera's own event Looper before dispatch. */
final class CameraImagePreviewEvents {
    private CameraImagePreviewEvents() {}

    static void post(Object weakThis, byte[] frame, BooleanSupplier current, Runnable discarded)
            throws ReflectiveOperationException {
        Camera camera = (Camera) ((Reference<?>) weakThis).get();
        if (camera == null) {
            discarded.run();
            return;
        }
        // Camera's pinned framework EventHandler handles preview rearming/one-shot mode
        // and calls the app. Do not retain it in the Session: it owns a strong Camera.
        Field field = Camera.class.getDeclaredField("mEventHandler");
        field.setAccessible(true);
        Handler handler = (Handler) field.get(camera);
        if (handler == null) {
            discarded.run();
            return;
        }
        Message message = handler.obtainMessage(0x10 /* CAMERA_MSG_PREVIEW_FRAME */, 0, 0, frame);
        boolean queued = false;
        try {
            queued = handler.post(() -> {
                try {
                    if (current.getAsBoolean()) handler.handleMessage(message);
                    else discarded.run();
                } finally {
                    message.recycle();
                }
            });
            if (!queued) throw new ReflectiveOperationException("Camera event Looper is quitting");
        } finally {
            if (!queued) {
                message.recycle();
                discarded.run();
            }
        }
    }
}
