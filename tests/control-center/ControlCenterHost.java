/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.File;
import java.nio.file.Files;

/** Host boundaries do not replace production file publication or cleanup. */
public final class ControlCenterHost {
    public static void main(String[] args) throws Exception {
        Device.directory = Files.createTempDirectory("gesher-panel-open-").toFile();
        File requests = new File(Device.directory, ControlCenter.REQUESTS);
        try {
            SystemServer.protectedDevice = false;
            Zygote.exe = null;
            if (ControlCenter.open("com.example.app") || (requests.isDirectory() && requests.list().length != 0)) {
                throw new AssertionError("Unavailable launcher left a request behind");
            }
            Zygote.exe = "C:\\Gesher\\dalvikvm.exe";
            WindowsHost.opened = false;
            if (ControlCenter.open("com.example.app") || (requests.isDirectory() && requests.list().length != 0)) {
                throw new AssertionError("Failed shell launch left a request behind");
            }
            WindowsHost.fail = true;
            if (ControlCenter.open("com.example.app") || (requests.isDirectory() && requests.list().length != 0)) {
                throw new AssertionError("Throwing shell launch left a request behind");
            }
            WindowsHost.fail = false;
            WindowsHost.opened = true;
            if (!ControlCenter.open("com.example.app") || !(requests.isDirectory() && requests.list().length != 0)) {
                throw new AssertionError("Successful shell launch lost its request");
            }
            // Explicit service/WTS launch boundary: exercise production request
            // publication and finally cleanup without claiming native RPC/UI.
            SystemServer.protectedDevice = true;
            Zygote.exe = null;
            int queued = requests.list().length;
            int shellCalls = WindowsHost.calls;
            Zygote.panelOpened = false;
            if (ControlCenter.open("com.example.private") || requests.list().length != queued) {
                throw new AssertionError("Failed service launch left a request behind");
            }
            Zygote.panelFail = true;
            if (ControlCenter.open("com.example.private") || requests.list().length != queued) {
                throw new AssertionError("Throwing service launch left a request behind");
            }
            Zygote.panelFail = false;
            Zygote.panelOpened = true;
            if (!ControlCenter.open("com.example.private") || requests.list().length != queued + 1 ||
                    WindowsHost.calls != shellCalls || Zygote.panelCalls != 3) {
                throw new AssertionError("Service launch did not preserve its request and fixed boundary");
            }
            gesher.services.ControlCenterRequestsTest.main(new String[0]);
            System.out.println("ControlCenterHost all passed: desktop and service launcher publication/cleanup");
        } finally {
            ControlCenter.clearResults(Device.directory.getPath());
            requests.delete();
            requests.getParentFile().delete();
            Device.directory.delete();
        }
    }
}
class SystemServer {
    static boolean protectedDevice;
    static boolean isProtectedDevice() { return protectedDevice; }
    static void log(String message) { }
}
class Device { static File directory; static String dataDir() { return directory.getPath(); } }
class Zygote {
    static String exe;
    static boolean panelOpened, panelFail;
    static int panelCalls;
    static String exePath() { return exe; }
    static boolean nativeOpenControlPanel() {
        panelCalls++;
        if (panelFail) throw new UnsatisfiedLinkError("host service launcher unavailable");
        return panelOpened;
    }
}
class WindowsHost {
    static boolean opened, fail;
    static int calls;
    static String fullPath(String path) { return path; }
    static boolean openUrl(String path) {
        calls++;
        if (fail) throw new IllegalStateException("host launcher unavailable");
        return opened;
    }
}
