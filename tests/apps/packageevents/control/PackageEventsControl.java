/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.fixture;
import android.app.ActivityManager;
import android.content.Intent;
import com.gesher.app.Main;
import com.gesher.server.Device;
import com.gesher.server.Zygote;
import java.util.Properties;
public final class PackageEventsControl {
    public static void main(String[] args)throws Exception{
        if(args.length!=1 || !(args[0].equals("quiet1")||args[0].equals("quiet2")||args[0].equals("finish")
                ||args[0].equals("baseline-warm")||args[0].equals("baseline-finish")
                ||args[0].equals("probe1")||args[0].equals("probe2")))
            throw new IllegalArgumentException("Pass a fixture control enum");
        Properties state = Device.read(Device.stateFile());
        String device = state == null ? null : state.getProperty(Device.STATE_DEVICE);
        if (device == null || !device.matches("gesher-[A-Za-z0-9-]+")
                || !"true".equals(state.getProperty(Device.STATE_PROTECTED)))
            throw new AssertionError("Live owner-authenticated fixture device required");
        android.system.Os.setenv("GESHER_BINDER", device, true);
        String root = System.getenv("ANDROID_ROOT");
        // Main owns the framework native library in the boot class loader;
        // loading it from this control DEX first prevents Main from loading it.
        Main.bootstrap("fixture-package-events", root + "/build.prop", root + "/framework/framework-res.apk");
        if (!Device.alive(state, Device.SYSTEM_SERVER) || !Device.alive(state, Device.BINDERD)
                || !Zygote.nativePrepareProtectedOperator(Device.pid(state, Device.BINDERD),
                        Device.startTime(state, Device.BINDERD)))
            throw new AssertionError("Package-event fixture owner-shell admission failed");
        if(args[0].startsWith("probe")){
            android.content.pm.IPackageManager pm=android.content.pm.IPackageManager.Stub.asInterface(
                    android.os.ServiceManager.getService("package"));
            android.content.pm.PackageInfo p=pm.getPackageInfo("com.gesher.packageevents.target",0,0);
            int expected=args[0].equals("probe1")?1:2;
            if(p==null||p.getLongVersionCode()!=expected)throw new AssertionError("Target not durably installed");
            System.out.println("packageevents-control: target-installed version="+expected);return;
        }
        ActivityManager.getService().broadcastIntentWithFeature(null,null,new Intent("com.gesher.packageevents.CONTROL")
                .setPackage("com.gesher.packageevents.observer").putExtra("command",args[0]),
                null,null,0,null,null,null,null,null,-1,null,false,false,0);
        System.out.println("packageevents-control: submitted "+args[0]);
    }
}
