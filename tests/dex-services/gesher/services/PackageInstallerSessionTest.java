/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package gesher.services;

import android.content.IIntentSender;
import android.content.IIntentReceiver;
import android.content.Intent;
import android.content.IntentSender;
import android.content.pm.IPackageInstaller;
import android.content.pm.IPackageInstallerSession;
import android.content.pm.IPackageInstallerCallback;
import android.content.pm.IPackageManager;
import android.content.pm.InstallSourceInfo;
import android.content.pm.Signature;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.res.AssetManager;
import android.os.Bundle;
import android.os.IBinder;
import java.io.File;
import java.io.FileInputStream;
import java.io.OutputStream;
import java.lang.reflect.*;
import java.nio.file.Files;
import java.util.*;
import java.util.concurrent.Executor;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Supplier;

/** Offline server-local consent/owner injection; no app code, Google traffic, or real consent UI. */
public final class PackageInstallerSessionTest {
    private static int checks;
    private static void require(boolean condition, String reason) {
        if (!condition) throw new AssertionError(reason); checks++;
    }
    private static Object construct(Class<?> type, Class<?>[] types, Object... args) throws Exception {
        Constructor<?> c = type.getDeclaredConstructor(types); c.setAccessible(true); return c.newInstance(args);
    }
    private static Method method(Class<?> type, String name, Class<?>... args) throws Exception {
        Method m = type.getDeclaredMethod(name, args); m.setAccessible(true); return m;
    }
    private interface Action { void run() throws Exception; }
    /** Records the Windows shell steps (ADR 0028) a committed session takes; or fails them all. */
    private static Object shell(Class<?> serviceClass, List<String> steps, boolean failing) throws Exception {
        Class<?> type = Class.forName(serviceClass.getName() + "$DesktopShell");
        return Proxy.newProxyInstance(type.getClassLoader(), new Class<?>[]{type}, (proxy, called, values) -> {
            if (failing) throw new IllegalStateException("synthetic shell failure");
            if (called.getName().equals("installed")) {
                steps.add("installed " + values[0] + " " + values[1] + " " + values[2]); return null;
            }
            steps.add("prepare " + values[0]);
            return (Runnable)() -> steps.add("retired " + values[0]);
        });
    }
    private static void rejected(Action action, Class<? extends Throwable> expected) throws Exception {
        try { action.run(); }
        catch (Throwable e) {
            if (e instanceof InvocationTargetException) e = ((InvocationTargetException)e).getCause();
            require(expected.isInstance(e), "Wrong failure class: " + e.getClass().getName()); return;
        }
        throw new AssertionError("Operation should fail: " + expected.getSimpleName());
    }
    private static IntentSender receiver(AtomicReference<Intent> result) {
        return new IntentSender((IIntentSender)new IIntentSender.Stub() {
            @Override public void send(int code, Intent intent, String type, IBinder token,
                    IIntentReceiver finished, String permission, Bundle options) { result.set(intent); }
        });
    }
    private static int create(IPackageInstaller installer, String owner, String pkg) throws Exception {
        PackageInstaller.SessionParams p = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        p.appPackageName = pkg;
        // A store can ask for silent grants; this implementation must ignore that request.
        p.setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_NOT_REQUIRED);
        p.installFlags = 0x00000100; // AOSP INSTALL_GRANT_RUNTIME_PERMISSIONS, hidden from this framework export.
        return installer.createSession(p, owner, null, 0);
    }
    private static void allowlistSnapshot(IPackageInstaller service, String owner) throws Exception {
        PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        int all = service.createSession(params, owner, null, 0);
        params.setWhitelistedRestrictedPermissions(Collections.emptySet());
        require(service.getSessionInfo(all).getWhitelistedRestrictedPermissions()
                == PackageInstaller.SessionParams.RESTRICTED_PERMISSIONS_ALL,
                "Default restricted eligibility changed after session creation");
        require(service.openSession(all).getInstallFlags() == PackageManager.INSTALL_ALL_WHITELIST_RESTRICTED_PERMISSIONS,
                "Default session exposed unsupported flags or lost ALL eligibility");
        service.abandonSession(all);
        for (Set<String> empty : Arrays.<Set<String>>asList(null, Collections.emptySet())) {
            params.setWhitelistedRestrictedPermissions(empty);
            int id = service.createSession(params, owner, null, 0);
            require(service.getSessionInfo(id).getWhitelistedRestrictedPermissions().isEmpty()
                    && service.openSession(id).getInstallFlags() == 0, "Explicit empty/null selection became ALL");
            service.abandonSession(id);
        }
        params.setWhitelistedRestrictedPermissions(Set.of(android.Manifest.permission.READ_CALL_LOG,
                android.Manifest.permission.CAMERA, "fixture.UNKNOWN"));
        int subset = service.createSession(params, owner, null, 0);
        params.whitelistedRestrictedPermissions.clear();
        params.whitelistedRestrictedPermissions.add(android.Manifest.permission.WRITE_CALL_LOG);
        PackageInstaller.SessionInfo info = service.getSessionInfo(subset);
        require(info.getWhitelistedRestrictedPermissions().equals(Set.of(android.Manifest.permission.READ_CALL_LOG)),
                "Session selection was not frozen and sanitized against framework metadata");
        info.whitelistedRestrictedPermissions.clear();
        require(service.getSessionInfo(subset).getWhitelistedRestrictedPermissions().equals(Set.of(android.Manifest.permission.READ_CALL_LOG)),
                "SessionInfo changed the stored selection");
        service.abandonSession(subset);
    }
    private static void stage(IPackageInstaller installer, int id, File apk, String name) throws Exception {
        PackageInstaller.Session session = new PackageInstaller.Session(installer.openSession(id));
        try (OutputStream out = session.openWrite(name, 0, apk.length()); FileInputStream in = new FileInputStream(apk)) {
            byte[] buffer = new byte[4096];
            for (int n; (n = in.read(buffer)) != -1;) out.write(buffer, 0, n);
            session.fsync(out);
        }
    }
    private static void boundedBridge(File root) throws Exception {
        Class<?> type = Class.forName("com.gesher.server.InstallFileBridge");
        Class<?> reserve = Class.forName(type.getName() + "$Reserve");
        Class<?> transport = Class.forName(type.getName() + "$Transport");
        Object growth = Proxy.newProxyInstance(reserve.getClassLoader(), new Class<?>[]{reserve},
                (proxy, called, values) -> null);
        Object sockets = Proxy.newProxyInstance(transport.getClassLoader(), new Class<?>[]{transport},
                (proxy, called, values) -> {
                    if (called.getName().equals("create")) return android.os.ParcelFileDescriptor.createSocketPair();
                    ((android.os.ParcelFileDescriptor)values[0]).close(); return null;
                });
        AtomicReference<Boolean> completion = new AtomicReference<>();
        File target = new File(root, "bounded-synthetic.bin");
        Thread bridge = (Thread) construct(type,
                new Class<?>[]{File.class, long.class, long.class, reserve, java.util.function.Consumer.class, transport},
                target, 0L, 8L, growth, (java.util.function.Consumer<Boolean>)completion::set, sockets);
        android.os.ParcelFileDescriptor client = (android.os.ParcelFileDescriptor)
                method(type, "client").invoke(bridge);
        bridge.start();
        rejected(() -> {
            try (OutputStream output = new android.os.FileBridge.FileBridgeOutputStream(client)) {
                output.write(new byte[9]);
            }
        }, java.io.IOException.class);
        bridge.join(3000);
        require(!bridge.isAlive() && Boolean.FALSE.equals(completion.get()) && target.length() <= 8,
                "Bounded bridge accepted bytes past its limit or leaked its worker");
    }
    private static final class DeathBinder extends android.os.Binder {
        boolean alive = true;
        final List<IBinder.DeathRecipient> recipients = new ArrayList<>();
        @Override public android.os.IInterface queryLocalInterface(String descriptor) { return null; }
        @Override public boolean isBinderAlive() { return alive; }
        @Override public void linkToDeath(IBinder.DeathRecipient recipient, int flags) { recipients.add(recipient); }
        @Override public boolean unlinkToDeath(IBinder.DeathRecipient recipient, int flags) { return recipients.remove(recipient); }
        void die() {
            alive = false;
            for (IBinder.DeathRecipient recipient : new ArrayList<>(recipients)) recipient.binderDied();
        }
    }
    private static void callbacks(IPackageInstaller service, Class<?> serviceClass) throws Exception {
        DeathBinder binder = new DeathBinder();
        IPackageInstallerCallback a = IPackageInstallerCallback.Stub.asInterface(binder);
        IPackageInstallerCallback b = IPackageInstallerCallback.Stub.asInterface(binder);
        require(a != b && a.asBinder() == b.asBinder(), "Fixture did not produce distinct AIDL Proxy objects");
        Field field = serviceClass.getDeclaredField("mCallbacks"); field.setAccessible(true);
        for (int n = 0; n < 70; n++) {
            service.registerCallback(a, 0); service.unregisterCallback(b);
        }
        require(((Map<?,?>)field.get(service)).isEmpty() && binder.recipients.isEmpty(),
                "Cross-Proxy unregister leaked callbacks or death recipients");
        service.registerCallback(a, 0); service.registerCallback(b, 0);
        require(((Map<?,?>)field.get(service)).size() == 1 && binder.recipients.size() == 1,
                "Duplicate Binder registration leaked callbacks");
        binder.die();
        require(((Map<?,?>)field.get(service)).isEmpty() && binder.recipients.isEmpty(),
                "Callback Binder death did not release its registration");
    }
    private static void stageBytes(IPackageInstaller service, int id, String name, byte[] bytes) throws Exception {
        PackageInstaller.Session api = new PackageInstaller.Session(service.openSession(id));
        try (OutputStream output = api.openWrite(name, 0, bytes.length)) {
            output.write(bytes); api.fsync(output);
        }
    }
    private static byte[] dm(String pkg, long version) throws Exception {
        java.io.ByteArrayOutputStream bytes = new java.io.ByteArrayOutputStream();
        try (java.util.zip.ZipOutputStream zip = new java.util.zip.ZipOutputStream(bytes)) {
            zip.putNextEntry(new java.util.zip.ZipEntry("manifest.json"));
            zip.write(("{\"packageName\":\"" + pkg + "\",\"versionCode\":" + version + "}")
                    .getBytes(java.nio.charset.StandardCharsets.UTF_8));
            zip.closeEntry();
        }
        return bytes.toByteArray();
    }
    private static void metadata(IPackageInstaller service, File fixtures, File apk, String pkg,
            long version, Object pm, Class<?> apkClass, Class<?> pmClass, AtomicReference<String> caller,
            AtomicReference<Boolean> allow, AtomicInteger prompts, List<Runnable> jobs,
            AtomicReference<Intent> result) throws Exception {
        caller.set("android"); allow.set(true);
        int id = create(service, "android", pkg);
        final IPackageInstallerSession naming = service.openSession(id);
        require(naming.fetchPackageNames().isEmpty(), "Session treated an unverified package hint as parsed APK identity");
        for (String bad : new String[]{"NUL", "con.apk", "aux.dm", "a.", "../file", "a/b", "C:file"}) {
            rejected(() -> naming.openWrite(bad, 0, 1), IllegalArgumentException.class);
        }
        rejected(() -> naming.openWrite("app.metadata", 0, 1), IllegalArgumentException.class);
        rejected(() -> naming.openWrite("base.digests", 0, 1), IllegalArgumentException.class);
        rejected(() -> naming.openWrite("base.apk.idsig", 0, 1), UnsupportedOperationException.class);
        rejected(() -> naming.openWrite("base.dm", 0, 64L * 1024 * 1024 + 1), IllegalArgumentException.class);
        stage(service, id, apk, "0"); // Public API permits arbitrary names with no .apk extension.
        require(naming.fetchPackageNames().equals(Collections.singletonList(pkg)), "Session did not parse the staged APK with an arbitrary filename");
        require(Arrays.asList(naming.getNames()).contains("0"), "Arbitrary APK filename disappeared");
        rejected(() -> naming.openWrite("0.digests", 0, 1), IllegalArgumentException.class);
        stageBytes(service, id, "Case", new byte[0]);
        rejected(() -> naming.openWrite("case", 0, 1), IllegalArgumentException.class);
        naming.abandon(); // The empty Case file must not become an ignored payload.

        id = create(service, "android", pkg);
        final IPackageInstallerSession session = service.openSession(id);
        byte[] hash = java.security.MessageDigest.getInstance("SHA-256").digest(Files.readAllBytes(apk.toPath()));
        byte[] signature = Files.readAllBytes(new File(fixtures, "checksum-signature.der").toPath());
        android.content.pm.Checksum[] digests = {new android.content.pm.Checksum(8, hash)};
        rejected(() -> session.setChecksums("0", new android.content.pm.Checksum[]{
                new android.content.pm.Checksum(8, new byte[1])}, null), IllegalArgumentException.class);
        rejected(() -> session.setChecksums("0", new android.content.pm.Checksum[]{digests[0], digests[0]}, null),
                IllegalArgumentException.class);
        rejected(() -> session.setChecksums("0", digests, new byte[]{1, 2, 3}), IllegalArgumentException.class);
        byte[] forged = signature.clone(); forged[forged.length - 1] ^= 1;
        rejected(() -> session.setChecksums("0", digests, forged), IllegalArgumentException.class);
        rejected(() -> session.setChecksums("0", new android.content.pm.Checksum[]{
                new android.content.pm.Checksum(8, new byte[32])}, signature), IllegalArgumentException.class);
        session.setChecksums("0", digests, signature);
        rejected(() -> session.setChecksums("0", digests, null), IllegalStateException.class);
        hash[0] ^= 1; signature[0] ^= 1; // The service must retain its own immutable copies.
        caller.set("foreign.application");
        rejected(session::openWriteAppMetadata, SecurityException.class);
        rejected(session::getAppMetadataFd, SecurityException.class);
        rejected(session::removeAppMetadata, SecurityException.class);
        rejected(() -> session.setChecksums("x", digests, null), SecurityException.class);
        caller.set("android");
        PackageInstaller.Session api = new PackageInstaller.Session(session);
        android.os.PersistableBundle metadata = new android.os.PersistableBundle();
        metadata.putString("fixture", "synthetic metadata"); metadata.putLong("long", Long.MAX_VALUE);
        api.setAppMetadata(metadata);
        require("synthetic metadata".equals(api.getAppMetadata().getString("fixture"))
                && api.getAppMetadata().getLong("long") == Long.MAX_VALUE, "SDK metadata round-trip failed");
        android.os.PersistableBundle shortMetadata = new android.os.PersistableBundle(); shortMetadata.putInt("short", 1);
        api.setAppMetadata(shortMetadata);
        require(api.getAppMetadata().size() == 1 && api.getAppMetadata().getInt("short") == 1,
                "Replacing metadata retained trailing old bytes");
        api.setAppMetadata(null);
        require(api.getAppMetadata().isEmpty() && session.getAppMetadataFd() == null,
                "Metadata removal did not remove stored bytes");
        try (OutputStream pending = new android.os.FileBridge.FileBridgeOutputStream(session.openWriteAppMetadata())) {
            rejected(session::seal, IllegalStateException.class);
            rejected(session::getAppMetadataFd, IllegalStateException.class);
            rejected(session::removeAppMetadata, IllegalStateException.class);
        }
        api.setAppMetadata(metadata);
        stage(service, id, apk, "0"); byte[] dexMetadata = dm(pkg, version); stageBytes(service, id, "0.dm", dexMetadata);
        Field sessions = service.getClass().getDeclaredField("mSessions"); sessions.setAccessible(true);
        Object serverSession = ((Map<?,?>)sessions.get(service)).get(id);
        Field staged = serverSession.getClass().getDeclaredField("stage"); staged.setAccessible(true);
        File directory = (File)staged.get(serverSession);
        method(Class.forName("com.gesher.server.InstallSessionMetadata"), "validateMetadata", File.class)
                .invoke(null, new File(directory, "app.metadata"));
        require(android.content.pm.parsing.ApkLiteParseUtils.parseApkLite(
                android.content.pm.parsing.result.ParseTypeImpl.forParsingWithoutPlatformCompat(),
                new File(directory, "0"), 0).isSuccess(), "Arbitrary-name APK failed preflight parsing");
        require(android.content.pm.dex.DexMetadataHelper.validateDexMetadataFile(
                android.content.pm.parsing.result.ParseTypeImpl.forParsingWithoutPlatformCompat(),
                new File(directory, "0.dm").getPath(), pkg, version).isSuccess(), "Valid DM failed preflight parsing");
        int before = prompts.get(); session.commit(receiver(result), false);
        rejected(() -> session.setChecksums("late", digests, null), IllegalStateException.class);
        rejected(session::openWriteAppMetadata, IllegalStateException.class);
        rejected(session::removeAppMetadata, IllegalStateException.class);
        jobs.remove(0).run();
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99) == PackageInstaller.STATUS_SUCCESS
                && prompts.get() == before + 1, "Metadata APK set did not require real consent/backend install: status="
                        + result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99) + " message="
                        + result.get().getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE)
                        + " prompts=" + prompts.get() + " before=" + before);
        Object installed = pmClass.getMethod("get", String.class).invoke(pm, pkg);
        File code = new File((String)apkClass.getField("apkPath").get(installed)).getParentFile();
        require(Arrays.equals(dexMetadata, Files.readAllBytes(new File(code, "base.dm").toPath())),
                "Associated DM was lost or not renamed with its APK");
        java.io.ByteArrayOutputStream expected = new java.io.ByteArrayOutputStream();
        java.io.DataOutputStream output = new java.io.DataOutputStream(expected); output.writeInt(8); output.writeInt(32);
        output.write(java.security.MessageDigest.getInstance("SHA-256").digest(Files.readAllBytes(apk.toPath())));
        require(Arrays.equals(expected.toByteArray(), Files.readAllBytes(new File(code, "base.digests").toPath()))
                && Arrays.equals(Files.readAllBytes(new File(fixtures, "checksum-signature.der").toPath()),
                        Files.readAllBytes(new File(code, "base.digests.signature").toPath())),
                "Installer advisory checksums/signature were forged, mutated or dropped");
        android.content.pm.IPackageManager manager = (android.content.pm.IPackageManager)pm;
        try (android.os.ParcelFileDescriptor fd = manager.getAppMetadataFd(pkg, 0)) {
            require(fd != null && "synthetic metadata".equals(android.os.PersistableBundle.readFromStream(
                    new android.os.ParcelFileDescriptor.AutoCloseInputStream(fd)).getString("fixture")),
                    "Published app metadata is not readable through the protected platform API");
        }
        require(manager.getAppMetadataSource(pkg, 0) == 2, "Installer metadata source was not reported truthfully");
        require(Arrays.equals((Object[])apkClass.getMethod("verifiedSignatures").invoke(installed),
                (Object[])apkClass.getMethod("verifySignatures", String.class).invoke(null, apk.getPath())),
                "Advisory checksum signer replaced the APK signing identity");

        for (int bad = 0; bad < 5; bad++) {
            id = create(service, "android", pkg); IPackageInstallerSession invalid = service.openSession(id);
            stage(service, id, bad == 3 ? new File(fixtures, "unsigned.apk") : apk, "0");
            if (bad == 0) stageBytes(service, id, "orphan.dm", dexMetadata);
            if (bad == 1) stageBytes(service, id, "0.dm", new byte[]{1, 2, 3});
            if (bad == 2) invalid.setChecksums("missing", digests, null);
            if (bad == 3) invalid.setChecksums("0", new android.content.pm.Checksum[]{
                    new android.content.pm.Checksum(8, java.security.MessageDigest.getInstance("SHA-256")
                            .digest(Files.readAllBytes(apk.toPath())))},
                    Files.readAllBytes(new File(fixtures, "checksum-signature.der").toPath()));
            if (bad == 4) try (OutputStream raw = new android.os.FileBridge.FileBridgeOutputStream(
                    invalid.openWriteAppMetadata())) { raw.write(new byte[]{0, 1, 2}); }
            before = prompts.get(); invalid.commit(receiver(result), false); jobs.remove(0).run();
            require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99) != PackageInstaller.STATUS_SUCCESS
                    && prompts.get() == before, "Invalid DM/checksum subject or signed-advisory unsigned APK reached consent: case="
                            + bad + " status=" + result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99)
                            + " prompts=" + prompts.get() + " before=" + before);
            require(pmClass.getMethod("get", String.class).invoke(pm, pkg) == installed,
                    "Invalid sidecar/checksum install changed published code");
        }
        id = create(service, "android", pkg);
        stage(service, id, new File(fixtures, "../identity-fixtures/rotated-no-data.apk"), "0");
        IPackageInstallerSession wrongSigner = service.openSession(id);
        wrongSigner.setChecksums("0", new android.content.pm.Checksum[]{new android.content.pm.Checksum(8,
                java.security.MessageDigest.getInstance("SHA-256").digest(Files.readAllBytes(apk.toPath())))},
                Files.readAllBytes(new File(fixtures, "checksum-signature.der").toPath()));
        wrongSigner.commit(receiver(result), false); jobs.remove(0).run();
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99) == PackageInstaller.STATUS_FAILURE_BLOCKED
                && pmClass.getMethod("get", String.class).invoke(pm, pkg) == installed,
                "A signed advisory checksum bypassed the real APK update signing/lineage checks");
        id = create(service, "android", pkg); IPackageInstallerSession oversized = service.openSession(id);
        rejected(() -> {
            try (OutputStream out = new android.os.FileBridge.FileBridgeOutputStream(oversized.openWriteAppMetadata())) {
                out.write(new byte[32_001]);
            }
        }, java.io.IOException.class);
        rejected(oversized::seal, IllegalStateException.class); oversized.abandon();

        id = create(service, "android", pkg); stage(service, id, apk, "0");
        service.openSession(id).commit(receiver(result), false); jobs.remove(0).run();
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99) == PackageInstaller.STATUS_SUCCESS,
                "Same APK without optional metadata failed");
        Object replacement = pmClass.getMethod("get", String.class).invoke(pm, pkg);
        File replacementCode = new File((String)apkClass.getField("apkPath").get(replacement)).getParentFile();
        require(!new File(replacementCode, "app.metadata").exists() && !new File(replacementCode, "base.digests").exists()
                && !new File(replacementCode, "base.dm").exists() && manager.getAppMetadataFd(pkg, 0) == null,
                "Same-content session incorrectly retained metadata from its previous install");
    }
    private static void declareInstallSource(com.gesher.server.ApkPackage source) throws Exception {
        var parsed = (com.android.internal.pm.parsing.pkg.PackageImpl)source.parsed;
        Field uses = parsed.getClass().getDeclaredField("usesPermissionMapping");
        uses.setAccessible(true);
        uses.set(parsed, new HashMap<>(parsed.getUsesPermissionMapping()));
        parsed.addUsesPermission(new com.android.internal.pm.pkg.component.ParsedUsesPermissionImpl(
                android.Manifest.permission.REQUEST_INSTALL_PACKAGES, 0, Set.of()));
    }

    private static void sourceMode(com.gesher.server.PackageManagerService pm, String name, int mode)
            throws Exception {
        var source = pm.get(name);
        if (!source.parsed.getRequestedPermissions().contains(android.Manifest.permission.REQUEST_INSTALL_PACKAGES)) {
            declareInstallSource(source);
        }
        require(pm.appOps().setModeIfCurrent(android.app.AppOpsManager.OP_REQUEST_INSTALL_PACKAGES,
                source, mode), "Install-source app-op was not recorded");
    }

    private static void until(java.util.function.BooleanSupplier condition, String message) throws Exception {
        long deadline = System.nanoTime() + java.util.concurrent.TimeUnit.SECONDS.toNanos(5);
        while (!condition.getAsBoolean() && System.nanoTime() < deadline) Thread.sleep(10);
        require(condition.getAsBoolean(), message);
    }

    private static Field field(Class<?> type, String name) throws Exception {
        Field value = type.getDeclaredField(name);
        value.setAccessible(true);
        return value;
    }

    private static Method startMethod(Object atm) throws Exception {
        Class<?> type = atm.getClass();
        Class<?> activities = Class.forName("[L" + type.getName() + "$ActivityRecord;");
        return method(type, "start", android.app.IApplicationThread.class, Intent.class,
                String.class, String.class, IBinder.class, String.class, int.class, activities);
    }

    /** The sender's authenticated Activity stays covered after the PendingIntent clears Binder identity. */
    @SuppressWarnings({"unchecked", "rawtypes"})
    private static List<android.app.servertransaction.ClientTransaction> sendForResult(Object atm,
            com.gesher.server.PackageManagerService pm, String creator, Intent action) throws Exception {
        String name = "fixture.packageinstaller.sender";
        int pid = 916017;
        var sender = ClipboardFixture.pkg(name, 12994, (byte)27);
        var manifest = (com.android.internal.pm.parsing.pkg.PackageImpl)
                com.android.internal.pm.parsing.pkg.PackageImpl.forTesting(name, sender.apkPath);
        manifest.setEnabled(true);
        manifest.setTargetSdkVersion(36);
        var activity = new com.android.internal.pm.pkg.component.ParsedActivityImpl();
        activity.setPackageName(name);
        activity.setName(name + ".Sender");
        activity.setEnabled(true);
        activity.setProcessName(name);
        manifest.addActivity(activity);
        ClipboardFixture.set(sender, "parsed", manifest.hideAsFinal());
        method(pm.getClass(), "add", com.gesher.server.ApkPackage.class).invoke(pm, sender);
        var component = new android.content.ComponentName(name, name + ".Sender");
        var info = pm.getActivityInfo(component, 0, 0);
        require(info != null && info.enabled, "PendingIntent sender needs an enabled Activity");
        var transactions = new ArrayList<android.app.servertransaction.ClientTransaction>();
        var appThread = new android.app.IApplicationThread.Default() {
            final IBinder token = new android.os.Binder();
            @Override public IBinder asBinder() { return token; }
            @Override public void scheduleTransaction(android.app.servertransaction.ClientTransaction transaction) {
                transactions.add(transaction);
            }
        };
        Class<?> atmClass = atm.getClass();
        Object am = field(atmClass, "mAm").get(atm);
        Object pending = method(am.getClass(), "pendingIntents").invoke(am);
        IIntentSender capability = (IIntentSender)method(pending.getClass(), "get", int.class,
                String.class, int.class, Intent[].class, String[].class, int.class)
                .invoke(pending, android.app.ActivityManager.INTENT_SENDER_ACTIVITY, creator, 730,
                        new Intent[]{action}, null, android.app.PendingIntent.FLAG_IMMUTABLE);
        long prior = android.os.Binder.clearCallingIdentity();
        try {
            android.os.Binder.restoreCallingIdentity(((long)sender.uid() << 32) | pid);
            Class<?> processType = Class.forName(atmClass.getName() + "$ProcessRecord");
            Object process = construct(processType,
                    new Class<?>[]{atmClass, int.class, android.app.IApplicationThread.class}, atm, pid, appThread);
            ClipboardFixture.set(process, "packageName", name);
            ClipboardFixture.set(process, "processName", name);
            ClipboardFixture.set(process, "packageCode", sender);
            ClipboardFixture.set(process, "ready", true);
            ((List<Object>)field(atmClass, "mProcesses").get(atm)).add(process);
            Class<?> recordType = Class.forName(atmClass.getName() + "$ActivityRecord");
            Object record = construct(recordType, new Class<?>[]{atmClass, android.content.pm.ActivityInfo.class,
                    Intent.class, int.class, int.class, String.class, recordType, String.class, int.class},
                    atm, info, new Intent().setComponent(component), 29, pid, name, null, null, -1);
            ClipboardFixture.set(record, "app", process);
            Class<? extends Enum> state = (Class<? extends Enum>)field(recordType, "state").getType();
            ClipboardFixture.set(record, "state", Enum.valueOf(state, "RESUMED"));
            ((List<Object>)field(atmClass, "mActivities").get(atm)).add(record);
            ((List<Object>)field(processType, "activities").get(process)).add(record);
            IBinder origin = (IBinder)field(recordType, "token").get(record);
            var api = (android.app.IActivityTaskManager)atm;
            require(api.startActivityIntentSender(appThread, capability, null, null, null, origin,
                            "install-result", 73, 0, 0, null) == android.app.ActivityManager.START_SUCCESS,
                    "The real ATM IntentSender entry point rejected the install action");
            require(transactions.stream().flatMap(t -> t.getTransactionItems().stream())
                            .anyMatch(item -> item instanceof android.app.servertransaction.PauseActivityItem),
                    "PendingIntent launch lost the authenticated sender's pause");
            api.getActivityClientController().activityPaused(origin);
            require(transactions.stream().flatMap(t -> t.getTransactionItems().stream())
                            .noneMatch(item -> item instanceof android.app.servertransaction.ActivityResultItem),
                    "Install result arrived before per-APK confirmation");
            return transactions;
        } finally {
            android.os.Binder.restoreCallingIdentity(prior);
        }
    }

    private static void confirmedSender(List<android.app.servertransaction.ClientTransaction> transactions)
            throws Exception {
        boolean confirmed = false;
        for (var transaction : transactions) {
            for (var item : transaction.getTransactionItems()) {
                if (!(item instanceof android.app.servertransaction.ActivityResultItem)) continue;
                for (Object result : (List<?>)ClipboardFixture.get(item, "mResultInfoList")) {
                    confirmed |= field(result.getClass(), "mRequestCode").getInt(result) == 73
                            && field(result.getClass(), "mResultCode").getInt(result) == android.app.Activity.RESULT_OK;
                }
            }
        }
        require(confirmed, "The sender did not receive its actual Android approval result");
    }

    private static void installSourceContinuation(IPackageInstaller service,
            com.gesher.server.PackageManagerService pm, Object atm, String pkg, File apk,
            AtomicReference<String> caller, AtomicReference<Boolean> allow, AtomicInteger prompts,
            AtomicReference<Runnable> duringConsent, List<Runnable> jobs) throws Exception {
        Field opener = Class.forName("com.gesher.server.ControlCenter").getDeclaredField("sOpenForResult");
        opener.setAccessible(true);
        Object original = opener.get(null);
        List<String> visits = new ArrayList<>();
        opener.set(null, Proxy.newProxyInstance(opener.getType().getClassLoader(),
                new Class<?>[]{opener.getType()}, (proxy, called, args) -> visits.add((String)args[1])));
        Class<?> atmClass = atm.getClass();
        Method shown = atmClass.getMethod("settingsScreensShown", int.class, long.class, String[].class);
        Method closed = atmClass.getMethod("settingsScreensClosed", int.class, long.class, String[].class);
        Method open = startMethod(atm);
        Method delegated = method(atmClass, "startActivityForVerifiedCreator", String.class,
                Intent.class, String.class, java.util.function.BooleanSupplier.class);
        Field endpoint = pm.getClass().getDeclaredField("mInstallerService");
        endpoint.setAccessible(true);
        Object originalService = endpoint.get(pm);
        endpoint.set(pm, service);
        int pid = android.os.Process.myPid();
        long birth = com.gesher.server.Zygote.startTime(pid);
        try {
            for (int outcome : new int[]{PackageInstaller.STATUS_FAILURE_ABORTED,
                    PackageInstaller.STATUS_FAILURE_BLOCKED, PackageInstaller.STATUS_SUCCESS}) {
                caller.set(pkg);
                sourceMode(pm, pkg, android.app.AppOpsManager.MODE_ERRORED);
                int before = prompts.get(), beforeVisits = visits.size();
                int id = create(service, pkg, pkg);
                stage(service, id, apk, "base.apk");
                AtomicReference<Intent> status = new AtomicReference<>();
                service.openSession(id).commit(receiver(status), false);
                jobs.remove(0).run();
                until(() -> status.get() != null, "Missing pending Android install action");
                Intent pending = status.getAndSet(null);
                Intent action = pending.getParcelableExtra(Intent.EXTRA_INTENT, Intent.class);
                require(pending.getIntExtra(PackageInstaller.EXTRA_STATUS, -99)
                            == PackageInstaller.STATUS_PENDING_USER_ACTION
                        && pending.getIntExtra(PackageInstaller.EXTRA_SESSION_ID, -1) == id
                        && action != null && PackageInstaller.ACTION_CONFIRM_INSTALL.equals(action.getAction())
                        && action.getIntExtra(PackageInstaller.EXTRA_SESSION_ID, -1) == id
                        && visits.size() == beforeVisits && prompts.get() == before,
                        "Installer did not deliver a sealed user action before showing consent");
                require(pm.getActivityInfo(action.getComponent(), 0, 0) != null
                        && pm.resolveIntent(action, null, 0, 0).activityInfo != null,
                        "PackageInstaller confirmation cannot be resolved");
                Intent missingToken = new Intent(PackageInstaller.ACTION_CONFIRM_INSTALL)
                        .setComponent(action.getComponent()).putExtra(PackageInstaller.EXTRA_SESSION_ID, id);
                require(open.invoke(atm, null, missingToken, null, pkg, null, null, -1, null)
                            .equals(android.app.ActivityManager.START_INTENT_NOT_RESOLVED),
                        "An intent without the issued confirmation was admitted");
                caller.set("foreign.application");
                rejected(() -> open.invoke(atm, null, action, null, pkg, null, null, -1, null),
                        SecurityException.class);
                int startResult;
                List<android.app.servertransaction.ClientTransaction> sender = null;
                if (outcome == PackageInstaller.STATUS_SUCCESS) {
                    rejected(() -> delegated.invoke(atm, pkg, action, null,
                            (java.util.function.BooleanSupplier)() -> false), SecurityException.class);
                    sender = sendForResult(atm, pm, pkg, action);
                    startResult = android.app.ActivityManager.START_SUCCESS;
                    caller.set(pkg);
                } else {
                    caller.set(pkg);
                    startResult = (Integer)open.invoke(atm, null, action, null, pkg, null, null, -1, null);
                }
                require(startResult == android.app.ActivityManager.START_SUCCESS && visits.size() == beforeVisits + 1,
                        "Valid continuation did not open the install-source settings");
                require(open.invoke(atm, null, action, null, pkg, null, null, -1, null)
                            .equals(android.app.ActivityManager.START_CANCELED),
                        "A replay opened a second confirmation window");
                String[] tokens = {visits.get(beforeVisits)};
                require(shown.invoke(atm, pid, birth, tokens).equals(1), "Install-source visit did not bind to the host");
                if (outcome != PackageInstaller.STATUS_FAILURE_ABORTED) {
                    sourceMode(pm, pkg, android.app.AppOpsManager.MODE_ALLOWED);
                    allow.set(true);
                }
                if (outcome == PackageInstaller.STATUS_FAILURE_BLOCKED) {
                    duringConsent.set(() -> {
                        try { sourceMode(pm, pkg, android.app.AppOpsManager.MODE_ERRORED); }
                        catch (Exception e) { throw new AssertionError(e); }
                    });
                }
                require(closed.invoke(atm, pid, birth, tokens).equals(1), "Owner host close was not accepted");
                if (outcome != PackageInstaller.STATUS_FAILURE_ABORTED) {
                    until(() -> !jobs.isEmpty(), "Granted source did not resume install");
                    jobs.remove(0).run();
                }
                until(() -> status.get() != null, "Missing terminal Android install status");
                if (sender != null) confirmedSender(sender);
                require(status.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99) == outcome,
                        "Incorrect terminal install status: " + status.get());
                require(prompts.get() == before + (outcome == PackageInstaller.STATUS_FAILURE_ABORTED ? 0 : 1),
                        "Windows consent was shown before Android authorization or repeated");
                require(open.invoke(atm, null, action, null, pkg, null, null, -1, null)
                            .equals(android.app.ActivityManager.START_INTENT_NOT_RESOLVED),
                        "A retired confirmation remained launchable");
            }
        } finally {
            endpoint.set(pm, originalService);
            opener.set(null, original);
        }
    }

    /** A preauthorized source must still launch the returned user-action intent. */
    private static void confirmAllowedSource(IPackageInstaller service, Object atm,
            com.gesher.server.PackageManagerService pm, int id, AtomicReference<Intent> result,
            List<Runnable> jobs, boolean systemPendingIntent) throws Exception {
        until(() -> result.get() != null, "Missing preauthorized install confirmation");
        Intent status = result.getAndSet(null);
        Intent action = status.getParcelableExtra(Intent.EXTRA_INTENT, Intent.class);
        require(status.getIntExtra(PackageInstaller.EXTRA_STATUS, -99)
                    == PackageInstaller.STATUS_PENDING_USER_ACTION
                && status.getIntExtra(PackageInstaller.EXTRA_SESSION_ID, -1) == id
                && action != null && jobs.isEmpty(),
                "Preauthorized installer skipped the pending per-install consent");
        Field endpoint = field(pm.getClass(), "mInstallerService");
        Object previous = endpoint.get(pm);
        endpoint.set(pm, service);
        try {
            int started;
            if (systemPendingIntent) {
                Method launch = method(atm.getClass(), "startActivityForVerifiedCreator", String.class,
                        Intent.class, String.class, java.util.function.BooleanSupplier.class);
                started = (Integer)launch.invoke(atm, "android", action, null,
                        (java.util.function.BooleanSupplier)() -> true);
            } else {
                started = (Integer)startMethod(atm).invoke(atm, null, action, null,
                        service.getSessionInfo(id).getInstallerPackageName(), null, null, -1, null);
            }
            require(started == android.app.ActivityManager.START_SUCCESS,
                    "Could not launch per-install consent for a preauthorized source");
            until(() -> !jobs.isEmpty(), "Preauthorized confirmation did not resume");
            jobs.remove(0).run();
            require(result.get() != null, "Preauthorized confirmation lost final status");
        } finally {
            endpoint.set(pm, previous);
        }
    }

    private static void installSource(IPackageInstaller service, IPackageManager pm, Object atm,
            File fixtures, String pkg, Object backend, Class<?> installerClass,
            AtomicReference<String> caller, List<Runnable> jobs, AtomicReference<Intent> result)
            throws Exception {
        File v2 = new File(fixtures, "v2only.apk"), rotated = new File(fixtures, "rotated.apk");
        InstallSourceInfo unknown = pm.getInstallSourceInfo(pkg, 0);
        require(unknown != null && unknown.getInstallingPackageName() == null
                && unknown.getInitiatingPackageName() == null && pm.getInstallerPackageName(pkg) == null,
                "Host install invented package attribution");
        require(pm.getInstallSourceInfo("fixture.missing", 0) == null,
                "Unknown target acquired install-source metadata");
        rejected(() -> pm.getInstallerPackageName("fixture.missing"), IllegalArgumentException.class);

        caller.set(pkg);
        sourceMode((com.gesher.server.PackageManagerService) pm, pkg, android.app.AppOpsManager.MODE_ALLOWED);
        PackageInstaller.SessionParams params =
                new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        params.setAppPackageName(pkg);
        params.setPackageSource(PackageInstaller.PACKAGE_SOURCE_STORE);
        params.setInstallerPackageName("fixture.fake.store");
        rejected(() -> service.createSession(params, pkg, null, 0), SecurityException.class);
        params.setInstallerPackageName(null);
        // The session opts out of AOSP's default (allowlist every requested restricted
        // permission) with an explicit list. The fixture requests no permissions, so "all"
        // would publish an empty allowlist; the explicit entry tells the two apart.
        Set<String> optOut = Set.of(android.Manifest.permission.ACCESS_BACKGROUND_LOCATION);
        params.setWhitelistedRestrictedPermissions(optOut);
        int id = service.createSession(params, pkg, null, 0);
        params.setPackageSource(PackageInstaller.PACKAGE_SOURCE_LOCAL_FILE);
        params.setWhitelistedRestrictedPermissions(Set.of());
        require(service.getSessionInfo(id).getPackageSource() == PackageInstaller.PACKAGE_SOURCE_STORE,
                "Session retained mutable package source input");
        require(optOut.equals(service.getSessionInfo(id).getWhitelistedRestrictedPermissions()),
                "Session did not report its explicit restricted-permission allowlist");
        stage(service, id, rotated, "download.apk");
        result.set(null);
        service.openSession(id).commit(receiver(result), false);
        jobs.remove(0).run();
        // The install is parked for the user's confirmation; it resumes from the prepared
        // install, which must still carry the session's opt-out rather than "all".
        Object parkedSession;
        Field sessions = field(service.getClass(), "mSessions");
        synchronized (sessions.get(service)) { parkedSession = ((Map<?, ?>)sessions.get(service)).get(id); }
        Object parked = field(parkedSession.getClass(), "confirmation").get(parkedSession);
        require(parked != null, "Preauthorized installer session was not parked for confirmation");
        Object prepared = field(parked.getClass(), "prepared").get(parked);
        require(List.copyOf(optOut).equals(method(prepared.getClass(), "restrictedAllowlist").invoke(prepared)),
                "Parked confirmation lost the session's restricted-permission opt-out");
        confirmAllowedSource(service, atm, (com.gesher.server.PackageManagerService)pm,
                id, result, jobs, false);
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99)
                == PackageInstaller.STATUS_SUCCESS, "Rotated installer session did not update");
        com.gesher.server.ApkPackage published = ((com.gesher.server.PackageManagerService)pm).get(pkg);
        require(optOut.equals(method(published.getClass(), "restrictedPermissionAllowlist").invoke(published)),
                "Confirmed install published another restricted-permission allowlist than the session's");
        InstallSourceInfo source = pm.getInstallSourceInfo(pkg, 0);
        Signature[] original = com.gesher.server.ApkPackage.verifySignatures(v2.getPath());
        require(pkg.equals(source.getInitiatingPackageName()) && pkg.equals(source.getInstallingPackageName())
                && pkg.equals(pm.getInstallerPackageName(pkg)), "Session owner was not recorded as installer");
        require(source.getPackageSource() == PackageInstaller.PACKAGE_SOURCE_STORE
                && source.getUpdateOwnerPackageName() == null && source.getOriginatingPackageName() == null,
                "Attribution invented an update owner or originating package");
        require(Arrays.equals(original, source.getInitiatingPackageSigningInfo().getApkContentsSigners()),
                "Installer certificates were taken from new target code instead of the initiating snapshot");

        // An identical session reinstall still updates provenance, with no new APK generation.
        sourceMode((com.gesher.server.PackageManagerService) pm, pkg, android.app.AppOpsManager.MODE_ALLOWED);
        id = service.createSession(params, pkg, null, 0);
        com.gesher.server.ApkPackage currentCode = ((com.gesher.server.PackageManagerService)pm).get(pkg);
        String currentPath = currentCode.apkPath;
        // Losing disposable compiled output must not retire the still-installed code.
        File oat = (File)method(Class.forName("com.gesher.server.Dexopt"), "oatDir", String.class)
                .invoke(null, new File(currentPath).getParent());
        Files.deleteIfExists(new File(oat, "base.odex").toPath());
        stage(service, id, rotated, "download.apk");
        result.set(null);
        service.openSession(id).commit(receiver(result), false);
        jobs.remove(0).run();
        confirmAllowedSource(service, atm, (com.gesher.server.PackageManagerService)pm,
                id, result, jobs, false);
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99)
                == PackageInstaller.STATUS_SUCCESS, "Identical source-attribution session failed");
        require(currentPath.equals(((com.gesher.server.PackageManagerService)pm).get(pkg).apkPath),
                "Attribution-only reinstall manufactured a new code generation");
        require(currentCode == ((com.gesher.server.PackageManagerService)pm).get(pkg),
                "Cache-only compilation retired the installed package identity");
        InstallSourceInfo current = pm.getInstallSourceInfo(pkg, 0);
        require(current.getPackageSource() == PackageInstaller.PACKAGE_SOURCE_LOCAL_FILE
                && current.getInitiatingPackageSigningInfo().getSigningCertificateHistory().length == 2,
                "Attribution-only reinstall lost declared category or verified signing lineage");

        method(installerClass, "install", String.class).invoke(backend, rotated.getPath());
        @SuppressWarnings("unchecked") Collection<com.gesher.server.ApkPackage> reopened = (Collection<
                com.gesher.server.ApkPackage>)method(installerClass, "loadInstalled").invoke(null);
        IPackageManager restarted = new com.gesher.server.PackageManagerService(reopened);
        InstallSourceInfo reloaded = restarted.getInstallSourceInfo(pkg, 0);
        require(pkg.equals(reloaded.getInstallingPackageName())
                && reloaded.getPackageSource() == current.getPackageSource()
                && Arrays.equals(reloaded.getInitiatingPackageSigningInfo().getSigningCertificateHistory(),
                        current.getInitiatingPackageSigningInfo().getSigningCertificateHistory()),
                "Host reopen or durable registry reload lost installer attribution");

        caller.set("android");
        params.setPackageSource(PackageInstaller.PACKAGE_SOURCE_DOWNLOADED_FILE);
        id = service.createSession(params, "android", null, 0);
        stage(service, id, rotated, "download.apk");
        service.openSession(id).commit(receiver(result), false);
        jobs.remove(0).run();
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99)
                == PackageInstaller.STATUS_SUCCESS, "Session without an app installer did not commit");
        InstallSourceInfo categoryOnly = pm.getInstallSourceInfo(pkg, 0);
        require(categoryOnly.getPackageSource() == PackageInstaller.PACKAGE_SOURCE_DOWNLOADED_FILE
                && categoryOnly.getInstallingPackageName() == null
                && categoryOnly.getInitiatingPackageName() == null,
                "Session lost its declared category or fabricated an app identity");
    }

    public static void main(String[] args) throws Exception {
        System.loadLibrary("android_runtime");
        AssetManager.createSystemAssetsInZygoteLocked(false, System.getenv("ANDROID_ROOT") + "/framework/framework-res.apk");
        File data = Files.createTempDirectory("gesher-package-sessions-").toFile();
        android.system.Os.setenv("ANDROID_DATA", data.getPath(), true);
        android.system.Os.setenv("GESHER_MICROG_SPOOF", "1", true);
        boundedBridge(data);
        File apk = new File(args[0], "v2only.apk");
        android.content.pm.parsing.result.ParseResult<android.content.pm.parsing.ApkLite> lite =
                android.content.pm.parsing.ApkLiteParseUtils.parseApkLite(
                    android.content.pm.parsing.result.ParseTypeImpl.forParsingWithoutPlatformCompat(), apk, 0);
        require(lite.isSuccess(), "Synthetic APK-lite parser failed: " + lite.getErrorMessage());
        Class<?> apkClass = Class.forName("com.gesher.server.ApkPackage");
        Class<?> pmClass = Class.forName("com.gesher.server.PackageManagerService");
        Class<?> atmClass = Class.forName("com.gesher.server.ActivityTaskManagerService");
        Class<?> installerClass = Class.forName("com.gesher.server.Installer");
        Class<?> serviceClass = Class.forName("com.gesher.server.PackageInstallerService");
        Class<?> consentClass = Class.forName(serviceClass.getName() + "$Consent");
        Class<?> transportClass = Class.forName("com.gesher.server.InstallFileBridge$Transport");
        Object parsed = apkClass.getMethod("parse", String.class).invoke(null, apk.getPath());
        // This directly registered package represents a running installer/client;
        // system-server startup prepares its storage before publishing it.
        apkClass.getMethod("prepareDataDirectories").invoke(parsed);
        String pkg = (String) apkClass.getField("packageName").get(parsed);
        Object pm = pmClass.getConstructor(Collection.class).newInstance(Collections.singletonList(parsed));
        Object atm = construct(atmClass, new Class<?>[]{pmClass}, pm);
        Class<?> notifications = Class.forName("com.gesher.server.NotificationManagerService");
        Class<?> amClass = Class.forName("com.gesher.server.ActivityManagerService");
        construct(amClass, new Class<?>[]{atmClass, pmClass, notifications}, atm, pm,
                construct(notifications, new Class<?>[0]));
        Object backend = construct(installerClass, new Class<?>[]{pmClass, atmClass, Map.class},
                pm, atm, new LinkedHashMap<>());
        AtomicReference<String> caller = new AtomicReference<>(pkg);
        AtomicReference<Boolean> allow = new AtomicReference<>(false);
        AtomicInteger prompts = new AtomicInteger();
        AtomicReference<Runnable> duringConsent = new AtomicReference<>();
        List<Runnable> jobs = Collections.synchronizedList(new ArrayList<>());
        Object consent = Proxy.newProxyInstance(consentClass.getClassLoader(), new Class<?>[]{consentClass},
                (proxy, called, values) -> {
                    require(pkg.equals(values[1]), "Consent did not describe verified package");
                    prompts.incrementAndGet();
                    Runnable change = duringConsent.getAndSet(null);
                    if (change != null) change.run();
                    return allow.get();
                });
        Object transport = Proxy.newProxyInstance(transportClass.getClassLoader(), new Class<?>[]{transportClass},
                (proxy, called, values) -> {
                    if (called.getName().equals("create")) return android.os.ParcelFileDescriptor.createSocketPair();
                    ((android.os.ParcelFileDescriptor)values[0]).close(); return null;
                });
        IPackageInstaller service = (IPackageInstaller) construct(serviceClass,
                new Class<?>[]{pmClass, Executor.class, consentClass, Supplier.class, transportClass}, pm,
                (Executor)jobs::add, consent, (Supplier<String>)caller::get, transport);
        method(serviceClass, "attach", atmClass, installerClass).invoke(service, atm, backend);
        callbacks(service, serviceClass);
        Field shellField = serviceClass.getDeclaredField("mShell"); shellField.setAccessible(true);
        Field windowsShell = serviceClass.getDeclaredField("WINDOWS_SHELL"); windowsShell.setAccessible(true);
        require(shellField.get(service) == windowsShell.get(null),
                "Committed sessions do not update the Windows shell by default");
        List<String> shellSteps = Collections.synchronizedList(new ArrayList<>());
        shellField.set(service, shell(serviceClass, shellSteps, false));
        allowlistSnapshot(service, pkg);
        rejected(() -> create(service, "not.the.caller", pkg), SecurityException.class);
        PackageInstaller.SessionParams advanced = new PackageInstaller.SessionParams(-1);
        rejected(() -> service.createSession(advanced, pkg, null, 0), IllegalArgumentException.class);
        PackageInstaller.SessionParams apex = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        apex.setInstallAsApex();
        rejected(() -> service.createSession(apex, pkg, null, 0), UnsupportedOperationException.class);
        caller.set("android");
        PackageInstaller.SessionParams explicitConsent = new PackageInstaller.SessionParams(
                PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        explicitConsent.appPackageName = pkg;
        explicitConsent.setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_REQUIRED);
        int explicitId = service.createSession(explicitConsent, "android", null, 0);
        stage(service, explicitId, apk, "base.apk");
        AtomicReference<Intent> explicitStatus = new AtomicReference<>();
        service.openSession(explicitId).commit(receiver(explicitStatus), false);
        jobs.remove(0).run();
        require(prompts.get() == 0, "Explicit host consent ran before its confirmation intent");
        caller.set("foreign.application");
        confirmAllowedSource(service, atm, (com.gesher.server.PackageManagerService)pm,
                explicitId, explicitStatus, jobs, true);
        require(explicitStatus.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99)
                        == PackageInstaller.STATUS_FAILURE_ABORTED,
                "Explicit confirmation from a trusted session was lost");
        prompts.set(0);
        caller.set(pkg);
        File sessionRoot = new File(data, "system/install-sessions");
        String[] stagesBefore = sessionRoot.list();
        int sessionsBefore = service.getAllSessions(0).getList().size();
        int jobsBefore = jobs.size(), promptsBefore = prompts.get();
        PackageInstaller.SessionParams noKill = new PackageInstaller.SessionParams(
                PackageInstaller.SessionParams.MODE_INHERIT_EXISTING);
        noKill.appPackageName = pkg;
        noKill.setDontKillApp(true);
        rejected(() -> service.createSession(noKill, pkg, null, 0), UnsupportedOperationException.class);
        require(service.getAllSessions(0).getList().size() == sessionsBefore
                && Arrays.equals(stagesBefore, sessionRoot.list())
                && jobs.size() == jobsBefore && prompts.get() == promptsBefore,
                "Unsupported no-kill install allocated a session or started work");
        PackageInstaller.SessionParams inherit = new PackageInstaller.SessionParams(
                PackageInstaller.SessionParams.MODE_INHERIT_EXISTING);
        inherit.appPackageName = pkg;
        int inherited = service.createSession(inherit, pkg, null, 0);
        require(service.getSessionInfo(inherited).getMode() == PackageInstaller.SessionParams.MODE_INHERIT_EXISTING,
                "Default inherited install mode was rejected or changed");
        service.abandonSession(inherited);
        require(service.getSessionInfo(inherited) == null, "Inherited positive control session survived abandonment");
        Set<String> stagesBeforeLarge = new HashSet<>(Arrays.asList(sessionRoot.list()));
        int large = create(service, pkg, pkg);
        try {
            IPackageInstallerSession largeSession = service.openSession(large);
            byte[] payload = {3, 1, 4, 1, 5};
            // Exercise the long-sized APK allowance through the actual writer,
            // without allocating or writing the declared eight gigabytes.
            try (PackageInstaller.Session api = new PackageInstaller.Session(largeSession);
                    OutputStream output = api.openWrite("large.apk", 0, 8L * 1024 * 1024 * 1024)) {
                output.write(payload); api.fsync(output);
            }
            try (android.os.ParcelFileDescriptor read = largeSession.openRead("large.apk");
                    java.io.InputStream input = new android.os.ParcelFileDescriptor.AutoCloseInputStream(read)) {
                require(read.getStatSize() == payload.length,
                        "Declared large APK length allocated or changed staged bytes");
                require(Arrays.equals(input.readNBytes(payload.length + 1), payload),
                        "Large declared APK length corrupted the small staged payload");
            }
        } finally {
            service.abandonSession(large);
        }
        require(service.getSessionInfo(large) == null, "Large APK positive control session survived abandonment");
        require(stagesBeforeLarge.equals(new HashSet<>(Arrays.asList(sessionRoot.list()))),
                "Large APK positive control left staged files after abandonment");
        int first = create(service, pkg, pkg);
        IPackageInstallerSession held = service.openSession(first);
        require(service.getSessionInfo(first).getRequireUserAction()
                == PackageInstaller.SessionParams.USER_ACTION_REQUIRED, "Caller bypassed consent requirement");
        // create() deliberately replaces the default ALL bit with only a privileged
        // runtime-grant request. No supported eligibility flag remains in this case.
        require(held.getInstallFlags() == 0
                && service.getSessionInfo(first).getWhitelistedRestrictedPermissions().isEmpty(),
                "Caller selected privileged grants or regained default ALL after clearing it");
        caller.set("foreign.application");
        rejected(() -> service.openSession(first), SecurityException.class);
        rejected(held::getNames, SecurityException.class);
        require(service.getAllSessions(0).getList().isEmpty(), "Foreign session metadata leaked");
        rejected(() -> service.setPermissionsResult(first, true), SecurityException.class);
        caller.set(pkg);
        rejected(() -> held.openWrite("../outside.apk", 0, 12), IllegalArgumentException.class);
        rejected(() -> held.openWrite("C:\\outside.apk", 0, 12), IllegalArgumentException.class);
        rejected(() -> held.openWrite("base.apk", -1, 12), IllegalArgumentException.class);
        rejected(() -> held.openWrite("base.apk", 0, 8L * 1024 * 1024 * 1024 + 1), IllegalArgumentException.class);
        rejected(() -> held.stageViaHardLink(apk.getPath()), SecurityException.class);
        stage(service, first, apk, "download-3492.apk");
        try (android.os.ParcelFileDescriptor read = held.openRead("download-3492.apk")) {
            byte[] actual = new android.os.ParcelFileDescriptor.AutoCloseInputStream(read).readAllBytes();
            require(Arrays.equals(actual, Files.readAllBytes(apk.toPath())), "FileBridge corrupted staged APK bytes");
        }
        sourceMode((com.gesher.server.PackageManagerService) pm, pkg, android.app.AppOpsManager.MODE_ALLOWED);
        AtomicReference<Intent> result = new AtomicReference<>();
        held.commit(receiver(result), false);
        require(result.get() == null && jobs.size() == 1, "Commit did not run asynchronously");
        rejected(() -> held.openWrite("new.apk", 0, 2), IllegalStateException.class);
        jobs.remove(0).run();
        require(prompts.get() == 0, "Windows consent appeared before the install's pending action was launched");
        confirmAllowedSource(service, atm, (com.gesher.server.PackageManagerService)pm,
                first, result, jobs, false);
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99)
                == PackageInstaller.STATUS_FAILURE_ABORTED && prompts.get() == 1,
                "Host denial did not produce honest aborted status: "
                        + result.get().getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE));
        require(pmClass.getMethod("get", String.class).invoke(pm, pkg) == parsed,
                "Denied install replaced existing code");
        require(service.getSessionInfo(first) == null, "Completed denied session survived");
        require(shellSteps.isEmpty(), "Denied install changed the Windows shell: " + shellSteps);
        rejected(held::getNames, IllegalStateException.class);

        // Stale installer identity after asynchronous capture cannot inherit an approval.
        int stale = create(service, pkg, pkg); stage(service, stale, apk, "base.apk");
        service.openSession(stale).commit(receiver(result), false);
        Object replacement = apkClass.getMethod("parse", String.class).invoke(null, apk.getPath());
        method(pmClass, "add", apkClass).invoke(pm, replacement); allow.set(true);
        jobs.remove(0).run();
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99)
                == PackageInstaller.STATUS_FAILURE_BLOCKED && prompts.get() == 1,
                "Stale installer reached consent or install");
        require(shellSteps.isEmpty(), "Blocked install changed the Windows shell: " + shellSteps);

        // Signed production Installer path, synthetic host approval, no application code executes.
        caller.set("android");
        int success = create(service, "android", pkg); stage(service, success, apk, "download.apk");
        service.openSession(success).commit(receiver(result), false); jobs.remove(0).run();
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99) == PackageInstaller.STATUS_SUCCESS,
                "Approved signed APK did not install through real backend");
        Object installed = pmClass.getMethod("get", String.class).invoke(pm, pkg);
        require(installed != replacement && (Boolean)apkClass.getMethod("hasVerifiedSigningIdentity").invoke(installed),
                "Success did not publish verified installed code");
        String installedPath = (String)apkClass.getField("apkPath").get(installed);
        require(Arrays.equals(Files.readAllBytes(new File(installedPath).toPath()), Files.readAllBytes(apk.toPath())),
                "Published bytes differ from approved APK");
        // Store installs (Aurora and others commit sessions) get the launcher's Start menu
        // shortcut and URL protocols from the system server, for the published code generation.
        require(shellSteps.size() == 1 && shellSteps.get(0).startsWith("installed " + pkg + " ")
                && shellSteps.get(0).endsWith(" true"), "Committed install did not register with the Windows shell: " + shellSteps);
        String shellCode = shellSteps.get(0).substring(("installed " + pkg + " ").length(),
                shellSteps.get(0).length() - " true".length());
        require(new File(shellCode, "base.apk").getAbsolutePath().equals(new File(installedPath).getAbsolutePath()),
                "Windows shell registered another code generation: " + shellCode + " vs " + installedPath);
        shellSteps.clear();
        // Best effort: a failing shell never turns a committed install into a failure.
        shellField.set(service, shell(serviceClass, shellSteps, true));
        int shellFails = create(service, "android", pkg); stage(service, shellFails, apk, "base.apk");
        service.openSession(shellFails).commit(receiver(result), false); jobs.remove(0).run();
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99) == PackageInstaller.STATUS_SUCCESS
                && pmClass.getMethod("get", String.class).invoke(pm, pkg) != null,
                "Windows shell failure changed the install result");
        shellField.set(service, shell(serviceClass, shellSteps, false));

        int raced = create(service, "android", pkg); stage(service, raced, apk, "base.apk");
        Object changed = apkClass.getMethod("parse", String.class).invoke(null, apk.getPath());
        duringConsent.set(() -> {
            try { method(pmClass, "add", apkClass).invoke(pm, changed); }
            catch (Exception e) { throw new AssertionError(e); }
        });
        service.openSession(raced).commit(receiver(result), false); jobs.remove(0).run();
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99) == PackageInstaller.STATUS_FAILURE_BLOCKED,
                "Approval survived a target-code replacement inside the consent dialog");
        require(pmClass.getMethod("get", String.class).invoke(pm, pkg) == changed,
                "Stale approval overwrote the changed target package");
        require(shellSteps.isEmpty(), "Blocked install changed the Windows shell: " + shellSteps);

        int unsigned = create(service, "android", pkg);
        stage(service, unsigned, new File(args[0], "unsigned.apk"), "base.apk");
        service.openSession(unsigned).commit(receiver(result), false); jobs.remove(0).run();
        require(result.get().getIntExtra(PackageInstaller.EXTRA_STATUS, -99) == PackageInstaller.STATUS_FAILURE_BLOCKED,
                "Unsigned store package was accepted");
        require(pmClass.getMethod("get", String.class).invoke(pm, pkg) == changed,
                "Rejected unsigned install changed package");
        require(shellSteps.isEmpty(), "Rejected install changed the Windows shell: " + shellSteps);
        int abandoned = create(service, "android", pkg);
        IPackageInstallerSession oldHandle = service.openSession(abandoned); oldHandle.abandon();
        rejected(oldHandle::getNames, IllegalStateException.class);
        int[] limited = new int[4];
        for (int n = 0; n < limited.length; n++) limited[n] = create(service, "android", pkg);
        rejected(() -> create(service, "android", pkg), IllegalStateException.class);
        for (int id : limited) service.abandonSession(id);
        caller.set(pkg);
        IPackageInstallerSession[] staleHandles = new IPackageInstallerSession[4];
        for (int n = 0; n < staleHandles.length; n++) {
            staleHandles[n] = service.openSession(create(service, pkg, pkg));
        }
        Object updatedOwner = apkClass.getMethod("parse", String.class).invoke(null, apk.getPath());
        method(pmClass, "add", apkClass).invoke(pm, updatedOwner);
        int recovered = create(service, pkg, pkg);
        require(service.getMySessions(pkg, 0).getList().size() == 1,
                "Installer update did not release stale sessions and their quota");
        for (IPackageInstallerSession staleHandle : staleHandles) rejected(staleHandle::getNames, SecurityException.class);
        service.abandonSession(recovered);
        metadata(service, new File(args[0]), apk, pkg, lite.getResult().getLongVersionCode(),
                pm, apkClass, pmClass, caller, allow, prompts, jobs, result);
        installSource(service, (IPackageManager)pm, atm, new File(args[0]), pkg, backend, installerClass,
                caller, jobs, result);
        installSourceContinuation(service, (com.gesher.server.PackageManagerService)pm,
                atm, pkg, new File(args[0], "rotated.apk"), caller, allow, prompts, duringConsent, jobs);
        System.out.println("PackageInstallerSessionTest all passed: " + checks + " checks");
    }
}
