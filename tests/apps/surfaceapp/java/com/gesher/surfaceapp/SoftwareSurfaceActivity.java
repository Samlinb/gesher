/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.surfaceapp;

import android.app.Activity;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.widget.FrameLayout;

/**
 * An explicit software window containing ordinary views and two SurfaceViews.
 * The Windows surfaces track reads the real window pixels in both phases:
 * a below-window surface, an above-window surface, and density-scaled bitmap
 * drawing must coexist without changing the Activity's Canvas mode.
 */
public final class SoftwareSurfaceActivity extends Activity {
    private final Handler mMain = new Handler(Looper.getMainLooper());
    private SurfaceView mBottom, mTop;
    private boolean mBottomReady, mTopReady, mCanvasReady, mScheduled;

    private static void say(String message) {
        System.out.println("software-surfaces: " + message);
        System.out.flush();
    }

    private static void frame(SurfaceHolder holder, int color) {
        Canvas canvas = holder.lockCanvas();
        if (canvas == null) throw new AssertionError("Software SurfaceView lockCanvas returned null");
        canvas.drawColor(color);
        holder.unlockCanvasAndPost(canvas);
    }

    private SurfaceView surface(boolean above) {
        SurfaceView view = new SurfaceView(this);
        if (above) view.setZOrderOnTop(true);
        view.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder holder) {}
            @Override public void surfaceChanged(SurfaceHolder holder, int format, int w, int h) {
                frame(holder, above ? Color.BLUE : Color.RED);
                if (above) mTopReady = true; else mBottomReady = true;
                ready();
            }
            @Override public void surfaceDestroyed(SurfaceHolder holder) {}
        });
        return view;
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.WHITE);
        mBottom = surface(false);
        root.addView(mBottom, SurfaceActivity.at(0, 0, 200, 200));
        root.addView(SurfaceActivity.box(this, Color.GREEN), SurfaceActivity.at(150, 150, 100, 100));
        mTop = surface(true);
        root.addView(mTop, SurfaceActivity.at(0, 250, 200, 200));
        root.addView(SurfaceActivity.box(this, Color.YELLOW), SurfaceActivity.at(150, 400, 100, 100));

        Bitmap bitmap = Bitmap.createBitmap(25, 25, Bitmap.Config.ARGB_8888);
        bitmap.eraseColor(Color.MAGENTA);
        bitmap.setDensity(160);
        root.addView(new View(this) {
            @Override protected void onDraw(Canvas canvas) {
                if (canvas.isHardwareAccelerated()) {
                    throw new AssertionError("Activity's explicit software Canvas was accelerated");
                }
                int oldDensity = canvas.getDensity();
                canvas.setDensity(320);
                if (canvas.getDensity() != 320) {
                    throw new AssertionError("Software Canvas ignored setDensity");
                }
                canvas.drawBitmap(bitmap, 0f, 0f, null);
                canvas.setDensity(oldDensity);
                if (!mCanvasReady) {
                    mCanvasReady = true;
                    say("software Canvas density 320 accepted");
                    ready();
                }
            }
        }, SurfaceActivity.at(250, 0, 100, 100));
        setContentView(root);
        mMain.postDelayed(() -> {
            if (!mScheduled) throw new AssertionError("Software window or SurfaceViews never drew");
        }, 20000);
    }

    private void ready() {
        if (mScheduled || !mBottomReady || !mTopReady || !mCanvasReady) return;
        mScheduled = true;
        // Let the submitted child frames invalidate and paint into the window.
        mMain.postDelayed(() -> {
            say("phase 1 ready");
            mMain.postDelayed(() -> {
                // No layout change or explicit View invalidation: publication of
                // a new child frame must repaint the software window itself.
                frame(mBottom.getHolder(), Color.CYAN);
                frame(mTop.getHolder(), Color.MAGENTA);
                mMain.postDelayed(() -> {
                    say("phase 2 ready");
                    mMain.postDelayed(() -> { say("done"); finish(); }, SurfaceActivity.HOLD_MS);
                }, 1000);
            }, SurfaceActivity.HOLD_MS);
        }, 1000);
    }

    @Override protected void onDestroy() {
        mMain.removeCallbacksAndMessages(null);
        super.onDestroy();
    }
}
