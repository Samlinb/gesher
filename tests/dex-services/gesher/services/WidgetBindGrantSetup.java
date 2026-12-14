/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import android.content.pm.ApplicationInfo;
import android.content.pm.IPackageManager;
import android.os.IBinder;
import android.os.ServiceManager;
import com.android.internal.appwidget.IAppWidgetService;
import com.gesher.app.Main;
import com.gesher.server.Device;
import com.gesher.server.Zygote;
import java.util.Properties;

/**
 * The test operator's "appwidget grantbind" (AOSP's cmds/appwidget): through the running
 * device's real appwidget Binder, as its authenticated owner shell, record that the user allowed PACKAGE to
 * bind widgets. Ordinary apps get this only from the user's answer in Gesher Widgets.
 *
 *   WidgetBindGrantSetup PACKAGE
 */
public final class WidgetBindGrantSetup {
    private static void require(boolean value, String why) { if (!value) throw new AssertionError(why); }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) throw new IllegalArgumentException("PACKAGE required");
        Properties state = Device.read(Device.stateFile());
        String device = state == null ? null : state.getProperty(Device.STATE_DEVICE);
        require(device != null && device.matches("gesher-[A-Za-z0-9-]+"), "Real fixture device is unavailable");
        require("true".equals(state.getProperty(Device.STATE_PROTECTED)),
                "Widget grant fixture requires the owner-authenticated device");
        android.system.Os.setenv("GESHER_BINDER", device, true);
        String root = System.getenv("ANDROID_ROOT");
        Main.bootstrap("fixture-widget-grant", root + "/build.prop", root + "/framework/framework-res.apk");
        require(Device.alive(state, Device.SYSTEM_SERVER) && Device.alive(state, Device.BINDERD), "Real fixture device generation is stale");
        // This pins the real broker process generation and verifies this Windows
        // owner before any Binder lookup. AdmitOperator assigns the shell role;
        // an environment UID never supplies the privilege to change bind consent.
        require(Zygote.nativePrepareProtectedOperator(Device.pid(state, Device.BINDERD),
                Device.startTime(state, Device.BINDERD)), "Widget grant owner-shell admission failed");
        IBinder packageBinder = ServiceManager.getService("package");
        IBinder widgetBinder = ServiceManager.getService("appwidget");
        require(packageBinder != null && widgetBinder != null
                && packageBinder.getClass().getName().equals("android.os.BinderProxy")
                && widgetBinder.getClass().getName().equals("android.os.BinderProxy"), "Actual remote appwidget service required");
        IPackageManager packages = IPackageManager.Stub.asInterface(packageBinder);
        ApplicationInfo installed = packages.getApplicationInfo(args[0], 0, 0);
        require(installed != null && args[0].equals(installed.packageName)
                && packages.getPackageUid(args[0], 0, 0) == installed.uid,
                "Widget host fixture installation changed");
        IAppWidgetService widgets = IAppWidgetService.Stub.asInterface(widgetBinder);
        require(!widgets.hasBindAppWidgetPermission(args[0], 0), "Widget host fixture was already allowed");
        widgets.setBindAppWidgetPermission(args[0], 0, true);
        require(widgets.hasBindAppWidgetPermission(args[0], 0), "Live bind grant readback failed");
        System.out.println("WidgetBindGrantSetup live bind grant package " + args[0] + " uid " + installed.uid);
    }
}
