/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.List;
import java.util.UUID;

/**
 * The Gesher device's processes: a zygote, lite. Windows has no fork, so an app process
 * is a new dalvikvm, started with this process's own runtime options (its command line up
 * to the main class) and {@link android.app.GesherAppProcess} as the main class, given its
 * package and a start sequence number it attaches with, as ActivityManagerService's
 * ProcessList asks the zygote for a process and pairs it by {@code startSeq}.
 *
 * <p>The natives (libandroid_runtime: compat/framework/services_zygote.cc) start a process
 * detached (no console window, a process group of its own, stdout and stderr appended to a
 * log file, no inherited handle but those), tell whether a process runs, end one, and keep
 * a job that ends everything in it with this process (the system server's: binderd,
 * servicemanager and the app processes go when it goes).
 */
public final class Zygote {
    private Zygote() {
    }

    static native int nativeSpawn(String commandLine, String[] setEnv, String[] unsetEnv,
            String logPath, boolean breakaway);
    static native boolean nativeProtectedRuntimeEnabled();
    public static native boolean nativeProtectedSystemServer();
    static native int nativeStartProtectedRuntime(String apkPath);
    static native boolean nativeOpenControlPanel();
    static native int nativeRefreshDesktopResources();
    private static native boolean nativeDesktopProcessAlive(int pid, long birth);
    /** The host pins the data directory and archive ACL. No key bytes cross JNI. */
    static native int nativeArchiveLegacyKeys(String dataDirectory, String archiveRoot, String binding);
    static native int nativeSpawnProtected(String packageName, String processName, String apkPath,
            String apkSha256, String signerSetSha256, String installationOwner, String[] archives, int uid, int targetSdk, long startSeq,
            String[] environment);
    static native int nativeSpawnInAppContainer(String commandLine, String[] setEnv,
            String[] unsetEnv, String logPath, String container, String displayName,
            String[] capabilities);
    private static native int[] nativeStartProtectedDevice(String device, String[] commands,
            String[] logs, String[] environment, boolean scoped);
    public static native void finishScopedStandardStreams();
    static native boolean nativeHasProtectedLaunchAuthority(boolean scoped);
    interface CapturePolicy {
        int MICROPHONE = 1;
        int CAMERA_START = 2;
        int CAMERA_CHECK = 3;
        int CAMERA_FINISH = 4;
        int CAMERA_RESET = 5;
        // NFC reader mode (ProtectedNfcPolicy); capture_policy.h's kNfc* kinds.
        int NFC_START = 6;
        int NFC_CHECK = 7;
        int NFC_FINISH = 8;
        boolean allowed(int uid, int kind, long installationHigh, long installationLow, long session,
                String attributionTag);
    }

    static native boolean nativeAttachCapturePermissionPolicy(CapturePolicy policy);
    static native int nativeOpenProtectedChildFile(int pid, long birth, String windowsPath);
    public static native boolean nativePrepareProtectedOperator(int brokerPid, long birth);
    private static native int nativeSpawnProtectedApp(String commandLine, String[] setEnv,
            String[] unsetEnv, String logPath, String container, String displayName,
            String[] capabilities, int uid, long installHigh, long installLow, long startSeq,
            long codePin, boolean unisolatedApproved);
    private static native int nativePrepareProtectedIsolation(String packageName, long high, long low, boolean desktop);
    private static native int nativeCommitProtectedIsolation(String packageName, long high, long low, boolean desktop);
    private static native boolean nativeRetireProtectedInstallation(String packageName, long high, long low);
    static native boolean nativeHeldInstallationCode(String codeDirectory, String quarantineDirectory);
    private static native boolean nativeChangeProtectedInstallation(String packageName, long installHigh,
            long installLow, boolean revoke);
    private static native boolean nativeStopProtectedInstallation(String packageName, long installHigh,
            long installLow, long stopThrough);
    static native int nativeEnsureAppContainer(String container, String displayName);
    static native int nativeGrantToAppContainer(String path, String container, int access,
            boolean inherit);
    static native int nativeRevokeFromAppContainer(String path, String container);
    static native int nativeSetAppContainerStorageAccess(String path, String container, int access,
            boolean inherit);
    static native int nativeProtectPrivateStorage(String path);
    static native int nativeGrantToCapability(String path, String capability, int access,
            boolean inherit);
    static native int nativePrepareSystemLinker();
    static native int nativeGrantPropertyAreaRead(String container);
    static native int nativeDeleteAppContainer(String container);
    static native int nativeSpawnCompiler(String commandLine, String[] setEnv, String[] unsetEnv,
            String logPath, int memoryMiB, int cpuRate);
    static native int nativeSpawnPrivateCompiler(String packageName, String apkPath, String apkSha256,
            String signerSha256, String scopeOwner, String[] archives, String tool, String[] arguments,
            int memoryMiB, int cpuRate);
    static native int nativeWaitChild(int pid, long identity, int timeoutMs, long cancel,
            boolean stopOnLowMemory);
    static native long nativeAvailableMemory();
    private static native int nativeRestartWithUid(int uid);
    private static native long nativePinStandaloneInput(String windowsPath);
    private static native void nativeReleaseStandaloneInput(long pin);
    private static native int nativeReadStandaloneInput(long pin, long offset, byte[] target)
            throws IOException;
    private static native int nativeRunContainedStandalone(String command, String container,
            String display, String[] capabilities, long pin, int uid);
    private static native int nativeRunPinnedCohost(String command, String container,
            String display, String[] capabilities, long pin, int uid,
            CohostPermissionHost permissions, String credential, String device,
            String[] external, int[] streams,
            String buildProp, String frameworkRes);
    static native boolean nativeCohostPermissionLive(long lease);
    static native boolean nativeCohostMatchesProcess(long lease, long pid, long birth);
    static native byte[] nativeCohostClipboardExchange(int operation, byte[] data);
    static native void nativeCancelCohost(long lease);
    public static native int[] captureCohostStreams() throws IOException;
    static native boolean nativeHasCohostPermissionScope();
    static native boolean nativeCohostOwnsApk(String windowsPath);
    static native boolean nativeCohostOwnsData(String credential, String device);
    static native int[] nativeCohostPermissionExchange(int operation, String[] names);
    static native long nativeStartTime(int pid);
    static native long nativeChildStartTime(int pid);
    static native int nativeExitCode(int pid);
    static native boolean nativeKill(int pid);
    static native boolean nativeKillChild(int pid, long startTime);
    static native boolean nativeJoinJob(int pid);
    static native long nativeLock(String name, int timeoutMs);
    static native void nativeUnlock(long handle);
    static native long nativeCreateEvent(String name);
    static native boolean nativeWaitEvent(long handle, int timeoutMs);
    static native boolean nativeSignalEvent(String name);
    static native boolean nativeWaitForBinder(String device, int pid, int timeoutMs);
    static native String nativeCommandLine();
    static native String nativeExePath();

    /** STILL_ACTIVE, the exit code of a process that runs. */
    public static final int STILL_ACTIVE = 259;

    /** Host-only read lease held before examining or starting this source file. */
    static final class StandaloneInput implements AutoCloseable {
        final String path;
        private volatile long pin;

        StandaloneInput(String path) {
            this.path = new File(path).getAbsolutePath();
            pin = nativePinStandaloneInput(windowsPath(this.path));
        }

        boolean isOpen() { return pin != 0; }

        void copyForVerification(Path target) throws IOException {
            if (pin == 0) throw new IllegalStateException("Standalone code lease is closed");
            byte[] bytes = new byte[128 * 1024];
            try (var out = Files.newOutputStream(target, StandardOpenOption.CREATE_NEW,
                    StandardOpenOption.WRITE)) {
                long offset = 0;
                for (;;) {
                    int size = nativeReadStandaloneInput(pin, offset, bytes);
                    if (size == 0) break;
                    out.write(bytes, 0, size);
                    offset += size;
                }
            }
        }

        int run(String command, String container, String display,
                String[] capabilities, int uid) {
            if (pin == 0) throw new IllegalStateException("Standalone code lease is closed");
            return nativeRunContainedStandalone(command, container, display, capabilities, pin, uid);
        }

        int runCohost(String command, String container, String display, String[] capabilities,
                int uid, CohostPermissionHost permissions, String credential, String device,
                String[] external, int[] streams, String buildProp, String frameworkRes) {
            if (!isOpen()) throw new IllegalStateException("Standalone code lease is closed");
            return nativeRunPinnedCohost(command, container, display, capabilities, pin, uid,
                    permissions, credential, device, external, streams, buildProp, frameworkRes);
        }

        @Override public void close() {
            nativeReleaseStandaloneInput(pin);
            pin = 0;
        }
    }

    /**
     * Re-enters the current standalone command with immutable UID/Binder identity.
     * The native supervisor preserves stdio and the child's exact exit status, and
     * owns a kill-on-close job so it cannot leave a relaunched application behind.
     */
    public static int restartWithUid(int uid) {
        if (uid < android.os.Process.FIRST_APPLICATION_UID) {
            throw new IllegalArgumentException("Standalone launch requires an application UID");
        }
        return nativeRestartWithUid(uid);
    }

    /**
     * Starts {@code commandLine} detached, its output appended to {@code logPath}, with
     * {@code GESHER_BINDER_UID} (the system server's) left out of its environment and
     * {@code setEnv} ({@code NAME=value}) added. Returns the pid.
     */
    public static int spawn(String commandLine, List<String> setEnv, String logPath,
            boolean breakaway) {
        new File(logPath).getParentFile().mkdirs();
        int pid = nativeSpawn(commandLine, setEnv.toArray(new String[0]),
                new String[] {"GESHER_BINDER_UID"}, windowsPath(logPath), breakaway);
        if (pid <= 0) {
            throw new IllegalStateException("starting " + commandLine + " failed: Win32 error "
                    + (-pid));
        }
        return pid;
    }

    /**
     * {@link #spawn} in the AppContainer {@code container} (ADR 0090), never breaking
     * away, its token with only these capabilities. Returns the pid.
     */
    static int spawnInAppContainer(String commandLine, List<String> setEnv, String logPath,
            String container, String displayName, List<String> capabilities) {
        new File(logPath).getParentFile().mkdirs();
        int pid = nativeSpawnInAppContainer(commandLine, setEnv.toArray(new String[0]),
                new String[] {"GESHER_BINDER_UID"}, windowsPath(logPath), container,
                displayName, capabilities.toArray(new String[0]));
        if (pid <= 0) {
            throw new IllegalStateException("starting " + commandLine + " in AppContainer "
                    + container + " failed: Win32 error " + (-pid));
        }
        return pid;
    }

    public static int[] startProtectedDevice(String device, List<String> commands,
            List<File> logs, List<String> environment) {
        return startProtectedDevice(device, commands, logs, environment, false);
    }

    public static int[] startProtectedDevice(String device, List<String> commands,
            List<File> logs, List<String> environment, boolean scoped) {
        String[] paths = new String[logs.size()];
        for (int i = 0; i < paths.length; i++) {
            File log = logs.get(i);
            log.getParentFile().mkdirs();
            paths[i] = windowsPath(log.getPath());
        }
        List<String> hostEnvironment = new ArrayList<>(environment);
        hostEnvironment.add("GESHER_ANDROID_DATA_HOST_PATH="
                + windowsPath(Device.dataDir()));
        int[] pids = nativeStartProtectedDevice(device, commands.toArray(new String[0]),
                paths, hostEnvironment.toArray(new String[0]), scoped);
        if (pids.length != 3) throw new IllegalStateException("Protected device startup failed");
        return pids;
    }

    static int spawnProtectedApp(String commandLine, List<String> setEnv, String logPath,
            String container, List<String> capabilities, ApkPackage pkg, long startSeq,
            StandaloneInput code) {
        return spawnControlledApp(commandLine, setEnv, logPath, container, capabilities,
                pkg, startSeq, code, false);
    }

    static int spawnUnisolatedApprovedApp(String commandLine, List<String> setEnv, String logPath,
            ApkPackage pkg, long startSeq) {
        return spawnControlledApp(commandLine, setEnv, logPath, "", List.of(), pkg, startSeq, null, true);
    }

    private static int spawnControlledApp(String commandLine, List<String> setEnv, String logPath,
            String container, List<String> capabilities, ApkPackage pkg, long startSeq,
            StandaloneInput code, boolean unisolatedApproved) {
        if (code != null && code.pin == 0) {
            throw new IllegalStateException("The protected APK lease is closed");
        }
        UUID owner = UUID.fromString(pkg.enabledStateOwner());
        int pid = nativeSpawnProtectedApp(commandLine, setEnv.toArray(new String[0]),
                new String[] {"GESHER_BINDER_UID"}, windowsPath(logPath), container,
                pkg.packageName, capabilities.toArray(new String[0]), pkg.uid(),
                owner.getMostSignificantBits(), owner.getLeastSignificantBits(), startSeq,
                code != null ? code.pin : 0, unisolatedApproved);
        if (pid <= 0) {
            throw new IllegalStateException("Protected launch failed for "
                    + pkg.packageName + " with Win32 error " + (-pid));
        }
        return pid;
    }

    static int prepareProtectedIsolation(ApkPackage pkg, boolean desktop) {
        UUID owner = UUID.fromString(pkg.enabledStateOwner());
        return nativePrepareProtectedIsolation(pkg.packageName, owner.getMostSignificantBits(), owner.getLeastSignificantBits(), desktop);
    }
    static int commitProtectedIsolation(ApkPackage pkg, boolean desktop) {
        UUID owner = UUID.fromString(pkg.enabledStateOwner());
        return nativeCommitProtectedIsolation(pkg.packageName, owner.getMostSignificantBits(), owner.getLeastSignificantBits(), desktop);
    }

    static boolean retireProtectedInstallation(String packageName, UUID owner) {
        return nativeRetireProtectedInstallation(packageName, owner.getMostSignificantBits(), owner.getLeastSignificantBits());
    }

    static boolean changeProtectedInstallation(ApkPackage pkg, boolean revoke) {
        UUID owner = UUID.fromString(pkg.enabledStateOwner());
        return nativeChangeProtectedInstallation(pkg.packageName, owner.getMostSignificantBits(),
                owner.getLeastSignificantBits(), revoke);
    }

    static void stopProtectedInstallation(ApkPackage pkg, long stopThrough) {
        UUID owner = UUID.fromString(pkg.enabledStateOwner());
        if (!nativeStopProtectedInstallation(pkg.packageName, owner.getMostSignificantBits(),
                owner.getLeastSignificantBits(), stopThrough)) {
            throw new IllegalStateException("Could not stop contained processes for "
                    + pkg.packageName);
        }
    }

    /** The process's creation time, 0 when it does not run. */
    public static long startTime(int pid) {
        return pid <= 0 ? 0 : nativeStartTime(pid);
    }

    /** Whether {@code pid} runs and is the process created at {@code startTime}. */
    public static boolean alive(int pid, long startTime) {
        long t = startTime(pid);
        return t != 0 && (startTime == 0 || t == startTime)
                || t == 0 && startTime != 0 && nativeProtectedSystemServer()
                && nativeDesktopProcessAlive(pid, startTime);
    }

    /** The exit code of a process this one started: STILL_ACTIVE, or -1 if unknown. */
    public static int exitCode(int pid) {
        return nativeExitCode(pid);
    }

    public static boolean kill(int pid) {
        return pid > 0 && nativeKill(pid);
    }

    /** Creation identity from the retained handle of a process this VM spawned. */
    static long childStartTime(int pid) {
        return pid <= 0 ? 0 : nativeChildStartTime(pid);
    }

    /** End exactly this retained child generation; never reopen or fall back to a PID. */
    static boolean killChild(int pid, long startTime) {
        return pid > 0 && startTime > 0 && nativeKillChild(pid, startTime);
    }

    /** Puts {@code pid} (0: this process) in this process's kill-on-close job. */
    public static boolean joinJob(int pid) {
        return nativeJoinJob(pid);
    }

    public static long lock(String name, int timeoutMs) {
        return nativeLock(name, timeoutMs);
    }

    public static void unlock(long handle) {
        nativeUnlock(handle);
    }

    public static long createEvent(String name) {
        return nativeCreateEvent(name);
    }

    public static boolean waitEvent(long handle, int timeoutMs) {
        return nativeWaitEvent(handle, timeoutMs);
    }

    public static boolean signalEvent(String name) {
        return nativeSignalEvent(name);
    }
    public static boolean waitForBinder(String device, int pid, int timeoutMs) {
        return nativeWaitForBinder(device, pid, timeoutMs);
    }

    /** The full path of this process's executable (dalvikvm.exe). */
    public static String exePath() {
        return nativeExePath();
    }

    /**
     * This dalvikvm's command line up to {@code mainClass}: the executable and the runtime's
     * options (boot class path, image, interpreter), to start another dalvikvm the same way.
     */
    public static String vmCommandLine(String mainClass) {
        return com.gesher.app.VmCommandLine.beforeMainClass(nativeCommandLine(), mainClass);
    }

    /** The command line of a dalvikvm like this one running {@code mainClass args}. */
    public static String commandLine(String vmCommandLine, String mainClass, List<String> args) {
        StringBuilder sb = new StringBuilder(vmCommandLine).append(' ').append(mainClass);
        for (String a : args) sb.append(' ').append(quote(a));
        return sb.toString();
    }

    /** An argument quoted as CommandLineToArgvW reads it. */
    public static String quote(String arg) {
        if (!arg.isEmpty() && arg.indexOf(' ') < 0 && arg.indexOf('\t') < 0
                && arg.indexOf('"') < 0) {
            return arg;
        }
        StringBuilder sb = new StringBuilder("\"");
        int backslashes = 0;
        for (int i = 0; i < arg.length(); i++) {
            char c = arg.charAt(i);
            if (c == '\\') {
                backslashes++;
                continue;
            }
            if (c == '"') backslashes = backslashes * 2 + 1;
            for (; backslashes > 0; backslashes--) sb.append('\\');
            sb.append(c);
        }
        for (backslashes *= 2; backslashes > 0; backslashes--) sb.append('\\');
        return sb.append('"').toString();
    }

    /**
     * A path for Win32: {@code /mnt/<drive>} selects that drive (ADR 0045), while a
     * drive-less path gets the runtime's drive (ADR 0010). A UNC share uses
     * {@code /mnt/unc/<server>/<share>}; '/' becomes '\'. The names under the root
     * have their Windows-reserved characters encoded, as gesher-base stores them
     * (ADR 0083), so the path names the file the app created.
     */
    public static String windowsPath(String path) {
        // Unix File/Path normalization folds a leading "//" to "/". Recognize
        // native UNC input before that normalization can turn it into a local path.
        if (path.startsWith("//") || path.startsWith("\\\\")) path = fromWindowsPath(path);
        String p = new File(path).getAbsolutePath();
        String unc = uncWindowsPath(p);
        if (unc != null) return unc;
        // Match gesher-base's DrivePath before adding the runtime drive. Otherwise
        // a Java file on /mnt/c/... becomes D:\mnt\c\... when the VM is on D:.
        if (p.startsWith("/mnt/") && p.length() >= 6
                && (p.charAt(5) >= 'A' && p.charAt(5) <= 'Z'
                        || p.charAt(5) >= 'a' && p.charAt(5) <= 'z')
                && (p.length() == 6 || p.charAt(6) == '/')) {
            return Character.toUpperCase(p.charAt(5)) + ":"
                    + (p.length() == 6 ? "\\" : encodeReserved(p.substring(6)).replace('/', '\\'));
        }
        p = encodeReserved(p).replace('/', '\\');
        if (p.startsWith("\\") && !p.startsWith("\\\\")) {
            String exe = exePath();
            if (exe != null && exe.length() > 2 && exe.charAt(1) == ':') {
                p = exe.substring(0, 2) + p;
            }
        }
        return p;
    }

    /**
     * A Windows path with a drive letter (a file picker's) as gesher-base's path model reads
     * it (docs/posix.md, gesher-app.ps1's NoDrive): no drive on Gesher's drive,
     * {@code /mnt/<drive>/...} on another. UNC roots use {@code /mnt/unc/server/share}
     * so Java normalization preserves them. Device namespaces are not file paths. An
     * encoded reserved character (ADR 0083) below the root comes back as itself; a UNC
     * server and share stay literal, as in gesher-base.
     */
    public static String fromWindowsPath(String path) {
        String p = path.replace('\\', '/');
        if (p.regionMatches(true, 0, "//?/UNC/", 0, 8)) return uncGuestPath(p.substring(8));
        if (p.startsWith("//?/")) {
            if (p.length() < 7 || !asciiDrive(p.charAt(4)) || p.charAt(5) != ':' || p.charAt(6) != '/')
                throw new IllegalArgumentException("Unsupported Windows file namespace: " + path);
            p = p.substring(4);
        } else if (p.startsWith("//")) {
            return uncGuestPath(p.substring(2));
        }
        if (p.length() >= 2 && p.charAt(1) == ':' && Character.isLetter(p.charAt(0))) {
            String rest = decodeReserved(p.substring(2));
            if (!rest.startsWith("/")) rest = "/" + rest;
            String exe = exePath();
            boolean sameDrive = exe != null && exe.length() > 1 && exe.charAt(1) == ':'
                    && Character.toLowerCase(exe.charAt(0)) == Character.toLowerCase(p.charAt(0));
            return sameDrive ? rest : "/mnt/" + Character.toLowerCase(p.charAt(0)) + rest;
        }
        return decodeReserved(p);
    }

    /**
     * Names under a Windows root with each character Windows reserves in a file name
     * ({@code < > : " | ? *} and 1-31) as U+F000 + c, as gesher-base's
     * {@code gesher/reserved_names.h} stores it (ADR 0083). '/' and '\' are kept.
     */
    private static String encodeReserved(String names) {
        StringBuilder sb = null;
        for (int i = 0; i < names.length(); i++) {
            char c = names.charAt(i);
            boolean reserved = reserved(c);
            if (reserved && sb == null) sb = new StringBuilder(names.length()).append(names, 0, i);
            if (sb != null) sb.append(reserved ? (char) (0xF000 + c) : c);
        }
        return sb == null ? names : sb.toString();
    }

    /** {@link #encodeReserved} undone; any other private-use character is kept. */
    private static String decodeReserved(String names) {
        StringBuilder sb = null;
        for (int i = 0; i < names.length(); i++) {
            char c = names.charAt(i);
            boolean encoded = c >= 0xF000 && c < 0xF080 && reserved((char) (c - 0xF000));
            if (encoded && sb == null) sb = new StringBuilder(names.length()).append(names, 0, i);
            if (sb != null) sb.append(encoded ? (char) (c - 0xF000) : c);
        }
        return sb == null ? names : sb.toString();
    }

    private static boolean reserved(char c) {
        return c >= 1 && c < 0x20 || ":*?\"<>|".indexOf(c) >= 0;
    }

    private static boolean asciiDrive(char c) {
        return c >= 'A' && c <= 'Z' || c >= 'a' && c <= 'z';
    }

    private static boolean uncRootComponent(String value) {
        if (value.isEmpty() || value.equals(".") || value.equals("..")) return false;
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            if (c < 32 || c == 127 || "/\\:*?\"<>|".indexOf(c) >= 0) return false;
        }
        return true;
    }

    private static void requireUncShare(String body) {
        int serverEnd = body.indexOf('/');
        int shareEnd = serverEnd < 0 ? -1 : body.indexOf('/', serverEnd + 1);
        if (serverEnd < 0 || !uncRootComponent(body.substring(0, serverEnd))
                || !uncRootComponent(body.substring(serverEnd + 1, shareEnd < 0 ? body.length() : shareEnd))
                || body.indexOf('\0') >= 0) {
            throw new IllegalArgumentException("UNC path requires a valid server and share: " + body);
        }
    }

    private static String uncGuestPath(String body) {
        requireUncShare(body);
        int shareEnd = body.indexOf('/', body.indexOf('/') + 1);
        if (shareEnd < 0) return "/mnt/unc/" + body;
        return "/mnt/unc/" + body.substring(0, shareEnd) + decodeReserved(body.substring(shareEnd));
    }

    private static String uncWindowsPath(String path) {
        String prefix = "/mnt/unc";
        if (!path.startsWith(prefix) || path.length() > prefix.length()
                && path.charAt(prefix.length()) != '/' && path.charAt(prefix.length()) != '\\'
                && path.charAt(prefix.length()) != ':') return null;
        if (path.length() <= prefix.length() || path.charAt(prefix.length()) != '/')
            throw new IllegalArgumentException("UNC path requires a server and share: " + path);
        String body = path.substring(prefix.length() + 1);
        requireUncShare(body);
        // The server and share hold no reserved character (requireUncShare); the names
        // under them are encoded as gesher-base stores them (ADR 0083).
        return "\\\\" + encodeReserved(body).replace('/', '\\');
    }
}
