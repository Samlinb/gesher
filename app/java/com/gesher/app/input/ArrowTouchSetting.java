/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.app.input;

import com.gesher.server.Device;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Properties;

/**
 * Whether an app's arrow keys are a touch joystick (docs/input.md, compat/input/
 * arrow_joystick.h) instead of DPAD keys. Off by default; per package, as
 * {@code arrows.<package>=touch[,ANCHOR_X,ANCHOR_Y,RADIUS]} (percent of the client area;
 * the radius of its shorter side) in {@code <data>/system/app-keys.properties}
 * ({@code gesher-app keys}). Each of the app's windows reads it when its input is
 * attached, so a change applies to the windows the app opens next (its next start).
 */
public final class ArrowTouchSetting {
    private ArrowTouchSetting() {
    }

    /** Defaults, in percent: where on-screen joysticks usually are. */
    public static final int DEFAULT_ANCHOR_X = 20;
    public static final int DEFAULT_ANCHOR_Y = 75;
    public static final int DEFAULT_RADIUS = 12;

    private static final String KEY = "arrows.";

    /** An app's setting; {@code enabled} false means DPAD keys, the default. */
    public static final class Value {
        public final boolean enabled;
        public final int anchorX, anchorY, radius;  // percent

        public Value(boolean enabled, int anchorX, int anchorY, int radius) {
            this.enabled = enabled;
            this.anchorX = anchorX;
            this.anchorY = anchorY;
            this.radius = radius;
        }

        static final Value OFF = new Value(false, DEFAULT_ANCHOR_X, DEFAULT_ANCHOR_Y, DEFAULT_RADIUS);

        /** Valid percents: anchor 0-100, radius 1-50. */
        public static boolean valid(int anchorX, int anchorY, int radius) {
            return anchorX >= 0 && anchorX <= 100 && anchorY >= 0 && anchorY <= 100
                    && radius >= 1 && radius <= 50;
        }
    }

    public static File file() {
        return new File(Device.dataDir(), "system/app-keys.properties");
    }

    private static Properties load() {
        Properties p = new Properties();
        File f = file();
        if (f.isFile()) {
            try (InputStream in = new FileInputStream(f)) {
                p.load(in);
            } catch (IOException | IllegalArgumentException e) {
                System.out.println("gesher-app: " + f + ": " + e);
            }
        }
        return p;
    }

    /** Parses a stored value; anything malformed is the default (DPAD keys). */
    static Value parse(String stored) {
        if (stored == null) return Value.OFF;
        String[] parts = stored.trim().split(",");
        if (!"touch".equals(parts[0].trim())) return Value.OFF;
        if (parts.length == 1) {
            return new Value(true, DEFAULT_ANCHOR_X, DEFAULT_ANCHOR_Y, DEFAULT_RADIUS);
        }
        if (parts.length != 4) return Value.OFF;
        try {
            int x = Integer.parseInt(parts[1].trim());
            int y = Integer.parseInt(parts[2].trim());
            int r = Integer.parseInt(parts[3].trim());
            return Value.valid(x, y, r) ? new Value(true, x, y, r) : Value.OFF;
        } catch (NumberFormatException e) {
            return Value.OFF;
        }
    }

    /** The package's saved setting. */
    public static Value get(String packageName) {
        if (packageName == null) return Value.OFF;
        try {
            return parse(load().getProperty(KEY + packageName));
        } catch (RuntimeException | LinkageError e) {
            return Value.OFF;  // no device data (a host-only fixture): the default
        }
    }

    /** Saves the package's setting; a disabled value removes it (DPAD keys, the default). */
    public static synchronized void save(String packageName, Value value) throws IOException {
        Properties p = load();
        if (value.enabled) {
            p.setProperty(KEY + packageName, "touch," + value.anchorX + "," + value.anchorY + ","
                    + value.radius);
        } else {
            p.remove(KEY + packageName);
        }
        File f = file();
        f.getParentFile().mkdirs();
        try (OutputStream out = new FileOutputStream(f)) {
            p.store(out, "Gesher's app keys: gesher-app keys PACKAGE touch [X Y RADIUS]|keys");
        }
    }

    /** Applies the package's setting to a window's input connection. */
    public static void apply(WindowInput input, String packageName) {
        Value v = get(packageName);
        if (!v.enabled) return;  // a new connection's joystick is off
        input.setArrowTouch(true, v.anchorX / 100f, v.anchorY / 100f, v.radius / 100f);
    }
}
