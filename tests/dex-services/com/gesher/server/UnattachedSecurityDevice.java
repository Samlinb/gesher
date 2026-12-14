/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.Process;
import android.os.ServiceManager;
import com.gesher.app.Main;
import java.io.File;
import java.lang.reflect.Field;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.List;
import java.util.Properties;
import java.util.concurrent.atomic.AtomicBoolean;

/** TestDEX-only supervisor. Ordinary production entry points never load this class. */
public final class UnattachedSecurityDevice {
    private static final String SERVICE = "gesher.fixture.unattached-security";
    private static final String DESCRIPTOR = "com.gesher.fixture.UnattachedSecurity";
    private static final String PACKAGE = "com.gesher.microgprobe";
    private static final int ACCOUNT = 1, IDENTITY = 2;

    private static void require(boolean value, String why) {
        if (!value) throw new AssertionError(why);
    }

    private static boolean ready(int pid) throws Exception {
        File file = Device.readyFile();
        return file.isFile() && Integer.toString(pid).equals(Files.readString(file.toPath()).trim());
    }

    private static File fixtureReadyFile() {
        return new File(Device.dataDir(), "system/unattached-security.ready");
    }

    private static boolean fixtureReady(int pid, long birth) throws Exception {
        File file = fixtureReadyFile();
        return file.isFile() && (pid + " " + birth).equals(Files.readString(file.toPath()).trim());
    }

    private static void record(Properties state, String name, int pid, long birth) {
        require(pid > 0 && birth > 0, "Owned device process has no live creation identity");
        state.setProperty(name, Integer.toString(pid));
        state.setProperty(name + ".start", Long.toString(birth));
    }

    private static void launch() throws Exception {
        require(!Device.stateFile().exists() && !Device.readyFile().exists(), "Fixture profile must be fresh");
        String device = "gesher-unattached-" + java.util.UUID.randomUUID();
        File logs = Device.logsDir();
        require(logs.isDirectory() || logs.mkdirs(), "Cannot create fixture logs");
        String executable = Zygote.exePath();
        String directory = executable.substring(0, executable.lastIndexOf('\\') + 1);
        String vm = Zygote.vmCommandLine(UnattachedSecurityDevice.class.getName());
        long[] births = new long[3];
        int[] children = Zygote.startProtectedDevice(device, List.of(
                Zygote.quote(directory + "binderd.exe") + " " + device,
                Zygote.quote(directory + "servicemanager.exe"),
                Zygote.commandLine(vm, UnattachedSecurityDevice.class.getName(), List.of("server"))),
                // Keep the original fixture's logs if a failing later launcher
                // starts a replacement device in the same log directory.
                List.of(new File(logs, device + "-binderd.log"), new File(logs, device + "-servicemanager.log"),
                        new File(logs, device + "-system_server.log")), List.of("GESHER_BINDER=" + device));
        try {
            // Capture every native-owned generation before any record validation
            // or filesystem publication can fail. Cleanup never depends on how
            // much of the Properties object was successfully populated.
            for (int i = 0; i < children.length; ++i) births[i] = Zygote.childStartTime(children[i]);
            Properties state = new Properties();
            state.setProperty(Device.STATE_DEVICE, device);
            state.setProperty(Device.STATE_PROTECTED, "true");
            state.setProperty(Device.STATE_SHUTDOWN_EVENT, Device.shutdownEventName());
            state.setProperty("started", Long.toString(System.currentTimeMillis()));
            record(state, Device.BINDERD, children[0], births[0]);
            record(state, Device.SERVICEMANAGER, children[1], births[1]);
            record(state, Device.SYSTEM_SERVER, children[2], births[2]);
            Device.write(Device.stateFile(), state);
            long deadline = System.nanoTime() + 60_000_000_000L;
            while ((!ready(children[2]) || !fixtureReady(children[2], births[2])) && System.nanoTime() < deadline) {
                require(Device.alive(state, Device.SYSTEM_SERVER) && Device.alive(state, Device.BINDERD),
                        "Genuine fixture SystemServer exited before readiness");
                Thread.sleep(10);
            }
            require(ready(children[2]) && fixtureReady(children[2], births[2]),
                    "Genuine fixture SystemServer/control-service readiness timed out");
        } catch (Throwable failure) {
            for (int i = children.length - 1; i >= 0; --i) {
                try {
                    if (births[i] == 0) births[i] = Zygote.childStartTime(children[i]);
                    int status = Zygote.exitCode(children[i]);
                    if (status == Zygote.STILL_ACTIVE) {
                        require(births[i] > 0 && Zygote.killChild(children[i], births[i]),
                                "Cannot stop exact partially started fixture child");
                        long deadline = System.nanoTime() + 5_000_000_000L;
                        while ((status = Zygote.exitCode(children[i])) == Zygote.STILL_ACTIVE
                                && System.nanoTime() < deadline) Thread.sleep(10);
                    }
                    require(status >= 0 && status != Zygote.STILL_ACTIVE,
                            "Partially started fixture child retirement is unconfirmed");
                } catch (Throwable cleanup) { failure.addSuppressed(cleanup); }
            }
            throw failure;
        }
        System.out.println("UnattachedSecurityDevice: genuine protected device ready");
    }

    private static String log(File file) throws Exception {
        require(file.isFile() && file.length() <= 65536, "Missing or oversized security probe log");
        return Files.readString(file.toPath(), StandardCharsets.UTF_8);
    }

    private static boolean unattached(Services.Created services, int pid, long sequence) throws Exception {
        synchronized (services.atm) {
            Field starting = ActivityTaskManagerService.class.getDeclaredField("mStarting");
            starting.setAccessible(true);
            return !((java.util.Map<?, ?>) starting.get(services.atm)).containsKey(sequence)
                    && services.atm.callerProcess(pid) == null;
        }
    }

    private static String probe(int operation, IBinder lifetime) throws Exception {
        Services.Created services = Services.sLast;
        require(services != null && SystemServer.isProtectedDevice(), "Genuine SystemServer services required");
        ApkPackage pkg = services.pm.get(PACKAGE);
        require(pkg != null, "Installed ordinary fixture package is missing from the live registry");
        require(pkg.uid() >= Process.FIRST_APPLICATION_UID && pkg.uid() <= 19999,
                "Fixture package has a nonapplication UID: " + pkg.uid());
        require(pkg.hasVerifiedSigningIdentity(), "Fixture package has no verified signing identity");
        // Use the same real preparation as normal AppSandbox admission before
        // retaining this test's exact package/owner and starting its child.
        services.pm.preparePackageResources(pkg);
        require(pkg.enabledStateOwner() != null, "Fixture package has no current installation owner");
        require(!SandboxOptOut.isApproved(pkg), "Fixture package unexpectedly has an isolation opt-out");
        String owner = pkg.enabledStateOwner();
        int uid = pkg.uid();
        long sequence;
        synchronized (services.atm) {
            // Reserve the real allocator's sequence, deliberately without a pending
            // Android start. Native enrollment alone must never attach this PID.
            Field counter = ActivityTaskManagerService.class.getDeclaredField("mNextStartSeq");
            counter.setAccessible(true);
            sequence = counter.getLong(services.atm);
            require(sequence > 0 && sequence < Long.MAX_VALUE, "Invalid live start sequence");
            counter.setLong(services.atm, sequence + 1);
        }
        String type = operation == ACCOUNT ? "AccountSecurityTest" : "IdentitySecurityTest";
        List<String> arguments = operation == ACCOUNT ? List.of("remote-denied")
                : List.of("remote-denied", PACKAGE, "android.permission.POST_NOTIFICATIONS");
        String command = Zygote.commandLine(Zygote.vmCommandLine(UnattachedSecurityDevice.class.getName()),
                "gesher.services." + type, arguments);
        File output = new File(Device.logsDir(), "unattached-" + operation + "-" + sequence + ".log");
        AtomicBoolean canceled = new AtomicBoolean();
        IBinder.DeathRecipient death = () -> canceled.set(true);
        lifetime.linkToDeath(death, 0);
        int pid = 0;
        long birth = 0;
        try {
            require(lifetime.isBinderAlive() && !canceled.get(), "Fixture controller exited");
            pid = AppSandbox.spawn(command, List.of("GESHER_UID=" + pkg.uid(),
                    "GESHER_APP_PACKAGE=" + PACKAGE), output, services.pm, pkg, PACKAGE, false, sequence, null);
            birth = Zygote.childStartTime(pid);
            require(pid > 0 && birth > 0 && unattached(services, pid, sequence),
                    "Enrolled child must have a real creation identity and no Android attachment");
            String receipt = "UnattachedSecurityDevice: native-enrolled pid=" + pid + " birth=" + birth
                    + " uid=" + uid + " package=" + PACKAGE + " owner=" + owner + " javaAttached=false";
            System.out.println(receipt);
            long deadline = System.nanoTime() + 60_000_000_000L;
            int status;
            while ((status = Zygote.exitCode(pid)) == Zygote.STILL_ACTIVE) {
                require(lifetime.isBinderAlive() && !canceled.get(), "Fixture controller disconnected");
                require(System.nanoTime() < deadline, "Enrolled security probe timed out");
                Thread.sleep(10);
            }
            String evidence = log(output);
            require(status == 0, type + " exited " + status + "\n" + evidence);
            require(services == Services.sLast && services.pm.get(PACKAGE) == pkg
                            && uid == pkg.uid() && owner.equals(pkg.enabledStateOwner()) && unattached(services, pid, sequence),
                    "Installation or Android attachment changed during the negative probe");
            String assertion = operation == ACCOUNT
                    ? "AccountSecurityTest: unattached Binder caller cannot read, modify, delete or impersonate account owner"
                    : "IdentitySecurityTest: real Binder rejects forged attachment and unattached permission mutation";
            require(evidence.contains(assertion) && evidence.contains(type + " all passed"),
                    "Exact service-level denial assertions are missing\n" + evidence);
            require(evidence.contains(type + ": remote caller uid=" + uid + " pid=" + pid),
                    "Remote service caller differs from the retained enrolled child\n" + evidence);
            return receipt + "\n" + evidence;
        } finally {
            try {
                if (pid > 0 && Zygote.exitCode(pid) == Zygote.STILL_ACTIVE) {
                    require(birth > 0 && Zygote.killChild(pid, birth), "Cannot retire exact security probe child");
                    long deadline = System.nanoTime() + 5_000_000_000L;
                    while (Zygote.exitCode(pid) == Zygote.STILL_ACTIVE && System.nanoTime() < deadline) Thread.sleep(10);
                    require(Zygote.exitCode(pid) != Zygote.STILL_ACTIVE, "Security probe child did not retire");
                }
            } finally { lifetime.unlinkToDeath(death, 0); }
        }
    }

    private static void server() {
        Thread worker = new Thread(() -> {
            try {
                // The readiness file is written only after the real main thread
                // loads the framework natives and publishes production services.
                long deadline = System.nanoTime() + 60_000_000_000L;
                // File creation precedes writing its PID. Seeing an empty file
                // must not terminate a genuine server during that write.
                while (!ready(Process.myPid()) && System.nanoTime() < deadline) Thread.sleep(10);
                require(ready(Process.myPid()), "Genuine SystemServer readiness unavailable");
                ServiceManager.addService(SERVICE, new Binder() {
                    @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                            throws android.os.RemoteException {
                        if (code != ACCOUNT && code != IDENTITY) return super.onTransact(code, data, reply, flags);
                        data.enforceInterface(DESCRIPTOR);
                        if (Binder.getCallingUid() != Process.SHELL_UID || Binder.getCallingPid() == Process.myPid())
                            throw new SecurityException("Exact native owner-shell controller required");
                        IBinder lifetime = data.readStrongBinder();
                        data.enforceNoDataAvail();
                        if (lifetime == null) throw new IllegalArgumentException("Live controller token required");
                        long identity = Binder.clearCallingIdentity();
                        try {
                            String evidence = probe(code, lifetime);
                            reply.writeNoException(); reply.writeString(evidence);
                        } catch (Exception | AssertionError failure) {
                            reply.writeException(new IllegalStateException(failure.toString()));
                        } finally { Binder.restoreCallingIdentity(identity); }
                        return true;
                    }
                });
                // Main's readiness precedes this worker's registration. Do not
                // report a usable fixture until its actual service is published.
                Files.writeString(fixtureReadyFile().toPath(), Process.myPid() + " " +
                        Zygote.startTime(Process.myPid()) + "\n", StandardCharsets.UTF_8);
            } catch (Throwable failure) {
                failure.printStackTrace();
                System.exit(1);
            }
        }, "unattached-security-fixture");
        worker.setDaemon(true); worker.start();
        java.util.ArrayList<String> arguments = new java.util.ArrayList<>(List.of("--persistent", "--protected-launch"));
        String idle = System.getenv("GESHER_IDLE_TIMEOUT");
        if (idle != null && !idle.isEmpty()) { arguments.add("--idle-timeout"); arguments.add(idle); }
        SystemServer.main(arguments.toArray(new String[0]), UnattachedSecurityDevice.class);
    }

    private static void control(int operation) throws Exception {
        Properties state = Device.read(Device.stateFile());
        require(state != null && "true".equals(state.getProperty(Device.STATE_PROTECTED))
                        && Device.alive(state, Device.BINDERD) && Device.alive(state, Device.SYSTEM_SERVER),
                "Live protected fixture device required");
        android.system.Os.setenv("GESHER_BINDER", state.getProperty(Device.STATE_DEVICE), true);
        require(Zygote.nativePrepareProtectedOperator(Device.pid(state, Device.BINDERD),
                Device.startTime(state, Device.BINDERD)), "Exact native owner-shell admission failed");
        IBinder service;
        long deadline = System.nanoTime() + 30_000_000_000L;
        while ((service = ServiceManager.checkService(SERVICE)) == null && System.nanoTime() < deadline) Thread.sleep(10);
        require(service != null && service.getClass().getName().equals("android.os.BinderProxy"), "Real fixture Binder required");
        Parcel request = Parcel.obtain(), reply = Parcel.obtain();
        try {
            request.writeInterfaceToken(DESCRIPTOR); request.writeStrongBinder(new Binder());
            require(service.transact(operation, request, reply, 0), "Fixture control transaction rejected");
            reply.readException();
            System.out.print(reply.readString());
        } finally { request.recycle(); reply.recycle(); }
    }

    public static void main(String[] args) throws Exception {
        require(args.length == 1, "Fixed fixture mode required");
        if (args[0].equals("server")) { server(); return; }
        String root = System.getenv("ANDROID_ROOT");
        Main.bootstrap("unattached-security-fixture", root + "/build.prop", root + "/framework/framework-res.apk");
        switch (args[0]) {
            case "launch": launch(); break;
            case "account": control(ACCOUNT); break;
            case "identity": control(IDENTITY); break;
            default: throw new IllegalArgumentException("Unknown fixed fixture mode");
        }
    }
}
