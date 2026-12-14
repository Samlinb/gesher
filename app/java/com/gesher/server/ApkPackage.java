/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.content.ComponentName;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.ComponentInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ProviderInfo;
import android.content.pm.ResolveInfo;
import android.content.pm.ServiceInfo;
import android.content.pm.Signature;
import android.content.pm.SigningDetails;
import android.content.pm.parsing.ApkLite;
import android.content.pm.parsing.ApkLiteParseUtils;
import android.content.pm.parsing.result.ParseResult;
import android.content.pm.parsing.result.ParseTypeImpl;
import android.os.Process;
import android.util.apk.ApkSignatureSchemeV2Verifier;
import android.util.apk.ApkSignatureSchemeV3Verifier;
import android.util.apk.SignatureNotFoundException;

import com.android.internal.pm.parsing.AppInfoUtils;
import com.android.internal.pm.parsing.PackageInfoCommonUtils;
import com.android.internal.pm.parsing.PackageParser2;
import com.android.internal.pm.parsing.pkg.ParsedPackage;
import com.android.internal.pm.pkg.component.ParsedActivity;
import com.android.internal.pm.pkg.component.ParsedComponent;
import com.android.internal.pm.pkg.component.ParsedIntentInfo;
import com.android.internal.pm.pkg.component.ParsedMainComponent;
import com.android.internal.pm.pkg.component.ParsedProvider;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.security.cert.CertificateEncodingException;
import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * An installed APK, parsed the way PackageManagerService parses one at install: with
 * framework.jar's {@link PackageParser2} (ParsingPackageUtils: the whole manifest, with
 * services, receivers, providers, permissions, meta-data and intent filters). Its
 * {@link PackageInfo}, {@link ApplicationInfo} and {@link ActivityInfo}s come from
 * {@link PackageInfoCommonUtils}, the framework's PackageInfoUtils for packages outside
 * PackageManagerService, plus what installing adds (paths, uid, data directories,
 * enabled). Its signing certificates are collected, not verified (gesher does not verify
 * signatures): apps read their own (GET_SIGNATURES, GET_SIGNING_CERTIFICATES), as WhatsApp
 * does for its registration token.
 */
public final class ApkPackage {
    /** Publisher identity used for persistent app capabilities across safe updates. */
    public String codeIdentity() { return NotificationManagerService.codeIdentity(this); }
    /** Flags for a PackageInfo with everything: every component, meta-data, permissions. */
    public static final long ALL = PackageManager.GET_ACTIVITIES
            | PackageManager.GET_RECEIVERS | PackageManager.GET_SERVICES
            | PackageManager.GET_PROVIDERS | PackageManager.GET_META_DATA
            | PackageManager.GET_CONFIGURATIONS | PackageManager.GET_PERMISSIONS
            | PackageManager.GET_SHARED_LIBRARY_FILES;

    /** Both kinds of components, as PackageManagerService adds when neither is asked for. */
    private static final long DIRECT_BOOT = PackageManager.MATCH_DIRECT_BOOT_AWARE
            | PackageManager.MATCH_DIRECT_BOOT_UNAWARE;

    // Tiny families cost less to generate directly than to index and copy.
    private static final int BATCH_METADATA_COMPONENTS = 8;

    public final String apkPath;
    public final ParsedPackage parsed;
    /** Activity name to requireContentUriPermissionFromCaller, read once from {@link #parsed}. */
    private volatile java.util.Map<String, Integer> mRequiredContentUriPermissions;
    public final String packageName;
    public final SharedLibraryGraph sharedLibraries;
    private final List<String> mLauncherActivities = new ArrayList<>();
    /** MAIN/INFO activities, which PackageManager.getLaunchIntentForPackage prefers. */
    private final List<String> mInfoActivities = new ArrayList<>();
    private long mInstallTime = System.currentTimeMillis();
    private long mUpdateTime = mInstallTime;
    private volatile PackageInstallSource mInstallSource = PackageInstallSource.UNKNOWN;
    // The install request's restricted-permission allowlist (AOSP SessionParams), applied
    // once when this generation is published. Null: no install request was recorded.
    private volatile java.util.Set<String> mRestrictedPermissionAllowlist;
    private String mDataDir;
    private AppDataStorage mDataStorage;
    private String mNativeLibraryDir;  // null: <data dir>/lib
    private String mPrimaryCpuAbi;     // null: no native code (NativeLibs.abiFor)
    private final boolean mHasCode;
    private Boolean mVerifiedMicrogSigner;
    // The authorities registration gives each provider class, computed once per parsed
    // package (see providerAuthorities()).
    private volatile Map<String, ProviderClaim> mProviderAuthorities;

    /**
     * What registration left a provider class: its first authority if it kept it, the
     * other authorities it kept (';'-joined, or null), and whether any went to an
     * earlier declaration.
     */
    private record ProviderClaim(String first, String others, boolean skipped) {}
    private int mUid;
    // Parsing an archive is not package admission. Only the server's identity
    // transaction may attach a stable UID after validating the complete candidate.
    private boolean mUidPending;
    private boolean mSystemAddon;
    private boolean mSigningIdentityChecked;
    private Signature[] mVerifiedSignatures;
    // A parsed APK's verified signing identity is immutable. A replacement APK gets
    // another ApkPackage; permission migration must not hash this certificate on
    // each lookup after full admission verification has already succeeded.
    private String mVerifiedSignerSha256;
    private int mVerifiedSignatureSchemeVersion;
    private com.android.apksig.SigningCertificateLineage mVerifiedLineage;
    // A parsed record can be used before a package service owns it (standalone tools).
    // Installed records all read the service's single atomic enabled-state snapshot.
    private volatile PackageEnabledStore.State mLocalEnabledState = PackageEnabledStore.State.DEFAULT;
    private volatile PackageEnabledStore mEnabledStore;
    private String mEnabledOwner;
    // Only a committed non-DONT_KILL_APP change retires this process generation.
    // Component cleanup itself follows AOSP's current enabled state at dispatch.
    private EnabledProcess mEnabledProcess;
    private static final class EnabledProcess implements java.util.function.BooleanSupplier {
        volatile boolean current = true;
        @Override public boolean getAsBoolean() { return current; }
    }

    synchronized java.util.function.BooleanSupplier enabledProcessLifetime() {
        if (mEnabledProcess == null) mEnabledProcess = new EnabledProcess();
        return mEnabledProcess;
    }

    synchronized void retireEnabledProcesses() {
        if (mEnabledProcess != null) mEnabledProcess.current = false;
        mEnabledProcess = null;
    }

    void attachEnabledState(PackageEnabledStore store, String owner) {
        mEnabledOwner = owner; mEnabledStore = store;
    }
    boolean hasEnabledState(PackageEnabledStore store) {
        return mEnabledStore == store && mEnabledOwner != null;
    }
    String enabledStateOwner() { return mEnabledOwner; }
    PackageEnabledStore.State enabledState() {
        PackageEnabledStore store = mEnabledStore;
        if (store != null) return store.state(packageName, mEnabledOwner);
        return mLocalEnabledState == null ? PackageEnabledStore.State.DEFAULT : mLocalEnabledState;
    }
    int applicationEnabledState() { return enabledState().application(); }

    int componentEnabledState(String name) {
        return enabledState().component(name);
    }

    synchronized void setComponentEnabledState(String name, int state) {
        PackageEnabledStore.State next = enabledState().component(name, state);
        if (mEnabledStore == null) mLocalEnabledState = next;
        else mEnabledStore.commit(Map.of(packageName, new PackageEnabledStore.Entry(mEnabledOwner, next)));
    }

    void clearComponentStates() {
        retireEnabledProcesses();
        mEnabledStore = null; mEnabledOwner = null;
        mLocalEnabledState = PackageEnabledStore.State.DEFAULT;
    }

    boolean matchesEnabledApplication(long flags) {
        return matchesEnabledApplication(enabledState(), flags);
    }

    enum ComponentKind { ACTIVITY, SERVICE, RECEIVER, PROVIDER }

    /** Admission after an asynchronous wait must use today's installed state and family. */
    boolean componentEnabled(String name, ComponentKind kind) {
        PackageEnabledStore.State state = enabledState();
        if (!matchesEnabledApplication(state, 0)) return false;
        List<? extends ParsedMainComponent> declarations = switch (kind) {
            case ACTIVITY -> parsed.getActivities();
            case SERVICE -> parsed.getServices();
            case RECEIVER -> parsed.getReceivers();
            case PROVIDER -> parsed.getProviders();
        };
        for (ParsedMainComponent component : declarations) {
            if (!component.getName().equals(name)) continue;
            return switch (state.component(name)) {
                case PackageManager.COMPONENT_ENABLED_STATE_ENABLED -> true;
                case PackageManager.COMPONENT_ENABLED_STATE_DISABLED -> false;
                default -> component.isEnabled();
            };
        }
        return false;
    }
    private boolean matchesEnabledApplication(PackageEnabledStore.State state, long flags) {
        if ((flags & PackageManager.MATCH_DISABLED_COMPONENTS) != 0) return true;
        return switch (state.application()) {
            case PackageManager.COMPONENT_ENABLED_STATE_ENABLED -> true;
            case PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
                    PackageManager.COMPONENT_ENABLED_STATE_DISABLED_USER -> false;
            case PackageManager.COMPONENT_ENABLED_STATE_DISABLED_UNTIL_USED ->
                    (flags & PackageManager.MATCH_DISABLED_UNTIL_USED_COMPONENTS) != 0 && parsed.isEnabled();
            default -> parsed.isEnabled();
        };
    }

    private ApkPackage(String apkPath, ParsedPackage parsed) throws IOException {
        this(apkPath, parsed, apkPath);
    }

    private ApkPackage(String apkPath, ParsedPackage parsed, String inspectedCode) throws IOException {
        this.apkPath = apkPath;
        this.parsed = parsed;
        this.packageName = parsed.getPackageName();
        if (PLATFORM_PACKAGE.equals(packageName)) {
            throw new SecurityException("The platform package name is reserved");
        }
        mUid = -1;
        mUidPending = true;
        parsed.setUid(-1);
        // Resolve the newly parsed APK, including before an install replaces the old one.
        sharedLibraries = SharedLibraryRegistry.resolve(parsed);
        mHasCode = parsed.isDeclaredHavingCode() && hasDex(inspectedCode);
        java.util.Map<String, Integer> requiredUriPermissions = new java.util.HashMap<>();
        for (ParsedActivity a : parsed.getActivities()) {
            int requiredUriPermission = a.getRequireContentUriPermissionFromCaller();
            if (requiredUriPermission != ActivityInfo.CONTENT_URI_PERMISSION_NONE) {
                requiredUriPermissions.put(a.getName(), requiredUriPermission);
            }
            boolean launcher = false;
            boolean info = false;
            for (ParsedIntentInfo intentInfo : a.getIntents()) {
                IntentFilter filter = intentInfo.getIntentFilter();
                if (!filter.hasAction(Intent.ACTION_MAIN)) continue;
                launcher |= filter.hasCategory(Intent.CATEGORY_LAUNCHER);
                info |= filter.hasCategory(Intent.CATEGORY_INFO);
            }
            if (info) mInfoActivities.add(a.getName());
            if (launcher) mLauncherActivities.add(a.getName());
        }
        mRequiredContentUriPermissions = requiredUriPermissions.isEmpty() ? java.util.Collections.emptyMap()
                : java.util.Collections.unmodifiableMap(requiredUriPermissions);
        mDataStorage = AppDataStorage.installed(new File(Device.dataDir()), packageName);
        mDataDir = mDataStorage.credential.toString();
    }

    /** PackageParser2's callback outside system_server: no compat change is enabled. */
    private static final class ParserCallback extends PackageParser2.Callback {
        @Override
        public boolean isChangeEnabled(long changeId, ApplicationInfo appInfo) {
            return false;
        }

        @Override
        public boolean hasFeature(String feature) {
            return false;
        }

        @Override
        public Set<String> getHiddenApiWhitelistedApps() {
            return Collections.emptySet();
        }

        @Override
        public Set<String> getInstallConstraintsAllowlist() {
            return Collections.emptySet();
        }
    }

    /** Parses one APK; unrelated files beside an external APK are never part of it. */
    public static ApkPackage parse(String apkPath) throws Exception {
        return parse(apkPath, new File(apkPath));
    }

    /** Verify the same read lease the contained launcher will hand to the APK VM. */
    static ApkPackage parseStandaloneInput(Zygote.StandaloneInput source) throws Exception {
        var scratch = Files.createTempDirectory("gesher-apk-admission-");
        var snapshot = scratch.resolve("base.apk");
        try {
            source.copyForVerification(snapshot);
            return parse(source.path, snapshot.toFile(), snapshot.toString(), true);
        } finally {
            Files.deleteIfExists(snapshot);
            Files.deleteIfExists(scratch);
        }
    }

    /**
     * Parses a complete, installer-owned code generation. PackageParser2's cluster path
     * merges feature manifests and builds the manifest-named split dependency graph;
     * merely appending sibling paths to ApplicationInfo cannot load isolated features.
     */
    public static ApkPackage parseCodeDirectory(String codePath) throws Exception {
        File directory = new File(codePath).getAbsoluteFile();
        File appRoot = new File(new File(Device.dataDir()).getCanonicalFile(), "app");
        File canonicalDirectory = directory.getCanonicalFile();
        if (!appRoot.equals(directory.getParentFile())
                || !directory.equals(canonicalDirectory)
                || !Files.isDirectory(directory.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            throw new SecurityException("Package code is outside the installed APK directory: "
                    + directory + "; canonical=" + canonicalDirectory + "; expected parent=" + appRoot);
        }
        File base = new File(directory, "base.apk");
        ApkLite baseLite = codeApkLite(base);
        if (baseLite.getSplitName() != null
                || !directory.getName().matches(java.util.regex.Pattern.quote(baseLite.getPackageName())
                        + "-[0-9]+")) {
            throw new IOException("Invalid installed base APK: " + base);
        }
        File[] apks = directory.listFiles((dir, name) -> name.endsWith(".apk"));
        if (apks == null) throw new IOException("Cannot read package code directory: " + directory);
        Set<String> requiredTypes = new HashSet<>();
        Set<String> splitTypes = new HashSet<>();
        for (File file : apks) {
            boolean isBase = file.equals(base);
            ApkLite split = isBase ? baseLite : codeApkLite(file);
            // Include versionCodeMajor: the framework's cluster-lite check only compares
            // the low versionCode, whereas an installed set must have one long version.
            if (!isBase && (!file.getName().startsWith("split_") || split.getSplitName() == null
                    || !baseLite.getPackageName().equals(split.getPackageName())
                    || baseLite.getLongVersionCode() != split.getLongVersionCode())) {
                throw new IOException("Inconsistent installed split APK: " + file);
            }
            if (split.getRequiredSplitTypes() != null) requiredTypes.addAll(split.getRequiredSplitTypes());
            if (split.getSplitTypes() != null) splitTypes.addAll(split.getSplitTypes());
        }
        // PackageInstallerSession enforces this before publishing a full APK set;
        // PackageParser2's cluster parser alone does not validate required split types.
        if (baseLite.isSplitRequired() && (apks.length <= 1 || !splitTypes.containsAll(requiredTypes))) {
            throw new android.content.pm.PackageParser.PackageParserException(
                    PackageManager.INSTALL_FAILED_MISSING_SPLIT,
                    "INSTALL_FAILED_MISSING_SPLIT: " + baseLite.getPackageName());
        }
        return parse(base.getPath(), directory);
    }

    /** The platform's own package (framework-res.apk), which no app may be. */
    public static final String PLATFORM_PACKAGE = "android";

    /** The package an APK's manifest declares (ApkLite: the manifest's head only). */
    public static String declaredPackageName(File apk) throws IOException {
        ParseResult<ApkLite> result = ApkLiteParseUtils.parseApkLite(
                ParseTypeImpl.forParsingWithoutPlatformCompat(), apk, 0);
        if (result.isError()) {
            throw new IOException("Cannot parse APK " + apk + ": " + result.getErrorMessage(),
                    result.getException());
        }
        return result.getResult().getPackageName();
    }

    /** Identify the base APK from the manifest before assembling a package cluster. */
    public static boolean isBaseApk(File file) throws IOException {
        return splitName(file) == null;
    }

    /** The manifest's package name of {@code file}, a base or a split APK. */
    public static String packageName(File file) throws IOException {
        return codeApkLite(file).getPackageName();
    }

    /** The manifest's {@code split} name of {@code file}; null for a base APK. */
    public static String splitName(File file) throws IOException {
        return codeApkLite(file).getSplitName();
    }

    static ApkLite codeApkLite(File file) throws IOException {
        if (file == null || !Files.isRegularFile(file.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            throw new IOException("Not a regular installed APK: " + file);
        }
        ParseResult<ApkLite> result = ApkLiteParseUtils.parseApkLite(
                ParseTypeImpl.forParsingWithoutPlatformCompat(), file, 0);
        if (result.isError()) {
            throw new IOException("Cannot parse installed APK " + file + ": "
                    + result.getErrorMessage(), result.getException());
        }
        return result.getResult();
    }

    static ParsedPackage parseManifest(File parseRoot) throws Exception {
        try (PackageParser2 parser = new PackageParser2(null /* separateProcesses */,
                null /* displayMetrics: the defaults */, null /* cacher */,
                new ParserCallback())) {
            return parser.parsePackage(parseRoot, 0 /* flags */, false /* useCaches */);
        }
    }

    private static ApkPackage parse(String apkPath, File parseRoot) throws Exception {
        return parse(apkPath, parseRoot, apkPath, false);
    }

    private static ApkPackage parse(String apkPath, File parseRoot, String inspectedCode,
            boolean pinnedStandalone) throws Exception {
        ParsedPackage pkg = parseManifest(parseRoot);
        if (pinnedStandalone) {
            // PackageParser2 uses the snapshot only for inspection. Keep both
            // framework-visible code paths on the originally requested APK.
            pkg.setPath(apkPath).setBaseApkPath(apkPath);
        }
        SigningDetails signing = signingDetails(inspectedCode);
        if (signing != null) {
            pkg.setSigningDetails(signing);
        }
        ApkPackage appPkg = pinnedStandalone ? new ApkPackage(apkPath, pkg, inspectedCode)
                : new ApkPackage(apkPath, pkg);
        if (pinnedStandalone) appPkg.rememberVerifiedIdentity(inspectedCode);
        if (pkg.getSigningDetails() == null || pkg.getSigningDetails() == SigningDetails.UNKNOWN) {
            Signature[] verified = appPkg.verifiedSignatures();
            if (verified != null) {
                pkg.setSigningDetails(new SigningDetails(verified,
                        appPkg.mVerifiedSignatureSchemeVersion));
            }
        }
        return appPkg;
    }

    /**
     * The APK's signers from its v3 or v2 signing block, unverified, as ApkSignatureVerifier
     * collects them (with v3's proof-of-rotation: GET_SIGNATURES answers the oldest key of a
     * rotated one); null (no signatures) for an unsigned or v1-only APK. Not
     * ApkSignatureVerifier itself: this metadata probe needs only the embedded signing
     * blocks, without the v4 verifier's filesystem integrity/sidecar lookup.
     */
    private static SigningDetails signingDetails(String apkPath) {
        try {
            try {
                ApkSignatureSchemeV3Verifier.VerifiedSigner v3 =
                        ApkSignatureSchemeV3Verifier.unsafeGetCertsWithoutVerification(apkPath);
                Signature[] past = null;
                if (v3.por != null) {
                    past = new Signature[v3.por.certs.size()];
                    for (int i = 0; i < past.length; i++) {
                        past[i] = new Signature(v3.por.certs.get(i).getEncoded());
                        past[i].setFlags(v3.por.flagsList.get(i));
                    }
                }
                return new SigningDetails(signatures(new X509Certificate[][] {v3.certs}),
                        SigningDetails.SignatureSchemeVersion.SIGNING_BLOCK_V3, past);
            } catch (SignatureNotFoundException e) {
                // Not v3: try v2.
            }
            return new SigningDetails(signatures(
                    ApkSignatureSchemeV2Verifier.unsafeGetCertsWithoutVerification(apkPath)),
                    SigningDetails.SignatureSchemeVersion.SIGNING_BLOCK_V2);
        } catch (Throwable e) {
            return null;
        }
    }

    /** One Signature per signer, with its certificate chain (convertToSignatures). */
    private static Signature[] signatures(X509Certificate[][] signers) throws Exception {
        Signature[] signatures = new Signature[signers.length];
        for (int i = 0; i < signers.length; i++) {
            signatures[i] = new Signature(signers[i]);
        }
        return signatures;
    }

    /** One line about what was parsed, for logs (and the tests' checks). */
    public String describe() {
        int activities = 0;
        for (ParsedActivity a : parsed.getActivities()) {
            // The parser adds the system's AppDetailsActivity to every package.
            if (!PackageManager.APP_DETAILS_ACTIVITY_CLASS_NAME.equals(a.getName())) {
                activities++;
            }
        }
        return packageName + " parsed by PackageParser2: "
                + activities + " activities, "
                + parsed.getServices().size() + " services, "
                + parsed.getReceivers().size() + " receivers, "
                + parsed.getProviders().size() + " providers, targetSdk "
                + parsed.getTargetSdkVersion();
    }

    /** An explicit CE directory override; its separate DE directory is a sibling. */
    public void setDataDir(String dataDir) {
        mDataStorage = AppDataStorage.custom(dataDir);
        mDataDir = mDataStorage.credential.toString();
    }

    /** AOSP ScanPackageUtils permits this manifest default only for system packages. */
    private boolean defaultsToDeviceProtectedStorage() {
        return mSystemAddon && parsed.isDefaultToDeviceProtectedStorage();
    }

    /** The effective installed default area after system-package policy is applied. */
    public String dataDir() {
        return defaultsToDeviceProtectedStorage() ? deviceProtectedDataDir() : mDataDir;
    }

    public String credentialProtectedDataDir() {
        return mDataDir;
    }

    public String deviceProtectedDataDir() {
        return mDataStorage != null ? mDataStorage.device.toString()
                : mDataDir == null ? null : AppDataStorage.custom(mDataDir).device.toString();
    }

    /** Prepare a launch/new install, without guessing which manifest created legacy data. */
    public void prepareDataDirectories() throws IOException {
        storage().prepare(defaultsToDeviceProtectedStorage(), false);
    }

    /** Only the already committed installed manifest may authorize legacy default-DE migration. */
    void prepareInstalledDataDirectories() throws IOException {
        storage().prepare(defaultsToDeviceProtectedStorage(), true);
    }

    void prepareInstallDataDirectories(boolean replacing) throws IOException {
        if (replacing) storage().prepareUpdate(defaultsToDeviceProtectedStorage());
        else prepareDataDirectories();
    }

    private AppDataStorage storage() {
        return mDataStorage != null ? mDataStorage : AppDataStorage.custom(mDataDir);
    }

    /**
     * Where the package's native libraries are (an installed package's
     * {@code <code path>/lib/x86_64}); by default {@code <data dir>/lib}.
     */
    public void setNativeLibraryDir(String dir) {
        mNativeLibraryDir = dir;
    }

    /** The ABI of the package's native code (x86_64, arm64-v8a), or null if it has none. */
    public void setPrimaryCpuAbi(String abi) {
        mPrimaryCpuAbi = abi;
    }

    public String nativeLibraryDir() {
        return mNativeLibraryDir != null ? mNativeLibraryDir : mDataDir + "/lib";
    }

    /** When it was first installed and last updated (PackageInfo's times). */
    public void setInstallTimes(long firstInstallTime, long lastUpdateTime) {
        mInstallTime = firstInstallTime;
        mUpdateTime = lastUpdateTime;
    }

    void setInstallSource(PackageInstallSource source) {
        mInstallSource = source;
    }

    /**
     * AOSP InstallPackageHelper: INSTALL_ALL_WHITELIST_RESTRICTED_PERMISSIONS ({@code null})
     * allowlists every requested permission; otherwise exactly {@code permissions}.
     */
    void setRestrictedPermissionAllowlist(java.util.Collection<String> permissions) {
        mRestrictedPermissionAllowlist = java.util.Set.copyOf(permissions == null
                ? parsed.getRequestedPermissions() : permissions);
    }

    java.util.Set<String> restrictedPermissionAllowlist() { return mRestrictedPermissionAllowlist; }

    PackageInstallSource installSource() {
        PackageInstallSource source = mInstallSource;
        return source != null ? source : PackageInstallSource.UNKNOWN;
    }

    public long firstInstallTime() {
        return mInstallTime;
    }

    public long versionCode() {
        return parsed.getLongVersionCode();
    }

    public int uid() { return mUid; }
    public String sharedUserId() { return parsed != null ? parsed.getSharedUserId() : null; }
    boolean uidPending() { return mUidPending; }
    void assignUid(int uid) {
        mUid = uid;
        mUidPending = uid < 0;
        parsed.setUid(uid);
    }
    void setSystemAddon(boolean enabled) {
        if (enabled) {
            Signature[] verified = verifiedSignatures();
            if (verified == null) throw new SecurityException("Unverified system addon");
            // The pinned GSF proxy uses v1 only; the compatibility v2/v3 collector
            // above cannot supply its real package signature. Never substitute it.
            if (parsed.getSigningDetails() == null
                    || parsed.getSigningDetails() == SigningDetails.UNKNOWN) {
                try {
                    parsed.setSigningDetails(new SigningDetails(verified,
                            mVerifiedSignatureSchemeVersion));
                } catch (java.security.cert.CertificateException failure) {
                    throw new SecurityException("Invalid verified signer certificate", failure);
                }
            }
        }
        mSystemAddon = enabled;
    }
    public boolean isSystemAddon() { return mSystemAddon; }

    /** Current APK signers after full content verification, never the spoofed identity. */
    public synchronized Signature[] verifiedSignatures() {
        if (!mSigningIdentityChecked) {
            VerifiedIdentity identity = verifyIdentity(apkPath);
            // An interrupted verifier (a cancelled parallel pre-check) proves
            // nothing about the APK: leave it unchecked for the next caller.
            if (identity == null && Thread.currentThread().isInterrupted()) return null;
            mSigningIdentityChecked = true;
            if (identity != null) {
                mVerifiedSignatures = identity.signatures;
                mVerifiedLineage = identity.lineage;
                mVerifiedSignatureSchemeVersion = identity.signatureSchemeVersion;
            }
        }
        return mVerifiedSignatures == null ? null : mVerifiedSignatures.clone();
    }

    private void rememberVerifiedIdentity(String inspectedCode) {
        mSigningIdentityChecked = true;
        VerifiedIdentity identity = verifyIdentity(inspectedCode);
        if (identity != null) {
            mVerifiedSignatures = identity.signatures;
            mVerifiedLineage = identity.lineage;
            mVerifiedSignatureSchemeVersion = identity.signatureSchemeVersion;
        }
    }

    /** Matches a SHA-256 certificate digest against the verified APK identity. */
    synchronized boolean hasVerifiedSigningCertificate(byte[] certificate) {
        Signature[] current = verifiedSignatures();
        if (current == null) return false;
        final MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException impossible) {
            throw new AssertionError(impossible);
        }
        for (Signature signature : current) {
            if (MessageDigest.isEqual(certificate, digest.digest(signature.toByteArray()))) return true;
        }
        // Like Android, only a lone current signer can have signing history.
        if (current.length != 1 || mVerifiedLineage == null) return false;
        try {
            List<X509Certificate> history = mVerifiedLineage.getCertificatesInLineage();
            if (history.isEmpty() || !current[0].equals(new Signature(
                    history.get(history.size() - 1).getEncoded()))) return false;
            for (int i = 0; i < history.size() - 1; i++) {
                if (MessageDigest.isEqual(certificate, digest.digest(history.get(i).getEncoded()))) {
                    return true;
                }
            }
        } catch (CertificateEncodingException invalid) {
            return false;
        }
        return false;
    }

    public static Signature[] verifySignatures(String path) {
        VerifiedIdentity identity = verifyIdentity(path);
        return identity == null ? null : identity.signatures.clone();
    }

    private static final class VerifiedIdentity {
        final Signature[] signatures;
        final com.android.apksig.SigningCertificateLineage lineage;
        final int signatureSchemeVersion;
        VerifiedIdentity(Signature[] signatures, com.android.apksig.SigningCertificateLineage lineage,
                int signatureSchemeVersion) {
            this.signatures = signatures;
            this.lineage = lineage;
            this.signatureSchemeVersion = signatureSchemeVersion;
        }
    }

    private static VerifiedIdentity verifyIdentity(String path) {
        try {
            com.android.apksig.ApkVerifier.Result result = ApkSigningVerifier.verify(new File(path));
            if (result.isVerified() && !result.getSignerCertificates().isEmpty()) {
                Signature[] signatures = new Signature[result.getSignerCertificates().size()];
                for (int i = 0; i < signatures.length; i++) {
                    signatures[i] = new Signature(result.getSignerCertificates().get(i).getEncoded());
                }
                Arrays.sort(signatures, java.util.Comparator.comparing(Signature::toCharsString));
                // Only lineage returned by the successful full APK verifier is trusted.
                // The compatibility parser's unsafe certificate/proof collection is not.
                int scheme = result.isVerifiedUsingV31Scheme() || result.isVerifiedUsingV3Scheme()
                        ? SigningDetails.SignatureSchemeVersion.SIGNING_BLOCK_V3
                        : result.isVerifiedUsingV2Scheme()
                                ? SigningDetails.SignatureSchemeVersion.SIGNING_BLOCK_V2
                                : SigningDetails.SignatureSchemeVersion.JAR;
                return new VerifiedIdentity(signatures, result.getSigningCertificateLineage(), scheme);
            }
        } catch (Exception | LinkageError failure) {
            SystemServer.log("APK signing identity verification failed: "
                    + failure.getClass().getSimpleName());
        }
        return null;
    }

    public boolean hasVerifiedSigningIdentity() { return verifiedSignatures() != null; }

    /** Signing lineage derived solely from a successful full APK verifier. */
    synchronized SigningDetails verifiedSigningDetails() {
        Signature[] current = verifiedSignatures();
        if (current == null) return SigningDetails.UNKNOWN;
        try {
            Signature[] past = null;
            if (mVerifiedLineage != null) {
                List<X509Certificate> certificates = mVerifiedLineage.getCertificatesInLineage();
                if (!certificates.isEmpty() && current.length == 1
                        && current[0].equals(new Signature(certificates.get(certificates.size() - 1).getEncoded()))) {
                    past = new Signature[certificates.size()];
                    for (int i = 0; i < past.length; i++) {
                        X509Certificate certificate = certificates.get(i);
                        past[i] = new Signature(certificate.getEncoded());
                        var capabilities = mVerifiedLineage.getSignerCapabilities(certificate);
                        int flags = 0;
                        if (capabilities.hasInstalledData()) flags |= SigningDetails.CertCapabilities.INSTALLED_DATA;
                        if (capabilities.hasSharedUid()) flags |= SigningDetails.CertCapabilities.SHARED_USER_ID;
                        if (capabilities.hasPermission()) flags |= SigningDetails.CertCapabilities.PERMISSION;
                        if (capabilities.hasRollback()) flags |= SigningDetails.CertCapabilities.ROLLBACK;
                        if (capabilities.hasAuth()) flags |= SigningDetails.CertCapabilities.AUTH;
                        past[i].setFlags(flags);
                    }
                }
            }
            return new SigningDetails(current, mVerifiedSignatureSchemeVersion, past);
        } catch (Exception invalid) {
            throw new SecurityException("Invalid verified signing lineage", invalid);
        }
    }

    public synchronized String verifiedSignerSha256() {
        if (mVerifiedSignerSha256 != null) return mVerifiedSignerSha256;
        Signature[] signatures = verifiedSignatures();
        if (signatures == null || signatures.length != 1) return null;
        return mVerifiedSignerSha256 = certificateSha256(signatures[0].toByteArray());
    }

    private static String certificateSha256(byte[] certificate) {
        try {
            byte[] digest = java.security.MessageDigest.getInstance("SHA-256")
                    .digest(certificate);
            StringBuilder hex = new StringBuilder(64);
            for (byte b : digest) {
                hex.append(Character.forDigit((b >>> 4) & 15, 16));
                hex.append(Character.forDigit(b & 15, 16));
            }
            return hex.toString();
        } catch (java.security.NoSuchAlgorithmException impossible) {
            throw new AssertionError(impossible);
        }
    }

    public boolean signaturesMatch(ApkPackage other) {
        Signature[] current = verifiedSignatures();
        Signature[] theirs = other == null ? null : other.verifiedSignatures();
        return current != null && theirs != null && Arrays.equals(current, theirs);
    }

    /**
     * Installation continuity is broader than cross-package signature permission
     * equality: a verified forward key rotation may retain the predecessor's data.
     * Rollback, unrelated keys and multi-signer set changes remain rejected.
     */
    public boolean updateContinuityFrom(ApkPackage previous) {
        if (previous == null || !packageName.equals(previous.packageName)) return false;
        Signature[] current = verifiedSignatures();
        Signature[] before = previous.verifiedSignatures();
        if (current == null || before == null) return false;
        if (Arrays.equals(current, before)) return true;
        if (current.length != 1 || before.length != 1) return false;
        com.android.apksig.SigningCertificateLineage lineage;
        synchronized (this) { lineage = mVerifiedLineage; }
        if (lineage == null) return false;
        try {
            List<X509Certificate> certificates = lineage.getCertificatesInLineage();
            if (certificates.size() < 2 || !current[0].equals(new Signature(
                    certificates.get(certificates.size() - 1).getEncoded()))) return false;
            for (int i = 0; i + 1 < certificates.size(); i++) {
                X509Certificate ancestor = certificates.get(i);
                if (before[0].equals(new Signature(ancestor.getEncoded()))) {
                    return lineage.getSignerCapabilities(ancestor).hasInstalledData();
                }
            }
        } catch (Exception failure) {
            return false;
        }
        return false;
    }

    /** Oldest verified AUTH-retained ancestor; current-key fingerprints stay separate. */
    public String verifiedAuthSignerSha256() {
        Signature[] current = verifiedSignatures();
        if (current == null || current.length != 1) return null;
        com.android.apksig.SigningCertificateLineage lineage;
        synchronized (this) { lineage = mVerifiedLineage; }
        if (lineage != null) {
            try {
                List<X509Certificate> certificates = lineage.getCertificatesInLineage();
                if (!certificates.isEmpty() && current[0].equals(new Signature(
                        certificates.get(certificates.size() - 1).getEncoded()))) {
                    for (int i = 0; i + 1 < certificates.size(); i++) {
                        X509Certificate ancestor = certificates.get(i);
                        if (lineage.getSignerCapabilities(ancestor).hasAuth()) {
                            return certificateSha256(ancestor.getEncoded());
                        }
                    }
                }
            } catch (Exception ignored) {
                // A valid current key does not inherit any unproven AUTH capability.
            }
        }
        return certificateSha256(current[0].toByteArray());
    }

    /** Official-addon policy over this generation's fully verified, unspoofed identity. */
    synchronized boolean hasVerifiedMicrogSigner() {
        if (mVerifiedMicrogSigner == null) {
            // verifiedSignerSha256() first performs full content verification, then
            // caches only on this ApkPackage. Do not derive a second, independent
            // signer result or share trust with another APK generation. Only the
            // v1 legacy GSF branch reads the file again, for its exact whole-file pin.
            mVerifiedMicrogSigner = GmsSignatureSpoofing.MICROG_CERT_SHA256.equals(verifiedSignerSha256())
                    && (mVerifiedSignatureSchemeVersion == SigningDetails.SignatureSchemeVersion.SIGNING_BLOCK_V2
                        || mVerifiedSignatureSchemeVersion == SigningDetails.SignatureSchemeVersion.SIGNING_BLOCK_V3
                        || mVerifiedSignatureSchemeVersion == SigningDetails.SignatureSchemeVersion.JAR
                            && GmsSignatureSpoofing.isPinnedLegacyGsf(apkPath));
        }
        return mVerifiedMicrogSigner;
    }

    /** The PackageInfo PackageManager.getPackageInfo answers for these flags. */
    public PackageInfo packageInfo(long flags) {
        return packageInfo(flags, false, null, enabledState());
    }

    private PackageInfo packageInfo(long flags, boolean providerQuery, String authority,
            PackageEnabledStore.State state) {
        if ((flags & DIRECT_BOOT) == 0) {
            flags |= DIRECT_BOOT;
        }
        // Include manifest-disabled declarations before applying installed overrides.
        // A provider query also needs both boot states: choose its registered first
        // component before either boot-state or enabled-state filtering.
        long generated = flags | PackageManager.MATCH_DISABLED_COMPONENTS | (providerQuery ? DIRECT_BOOT : 0);
        PackageInfo pi = PackageInfoCommonUtils.generate(parsed, generated, 0 /* userId */);
        installed(pi.applicationInfo, state, flags);
        requiredContentUriPermissions(pi.activities);
        pi.activities = installedComponents(pi.activities, pi.applicationInfo, flags, state);
        pi.receivers = installedComponents(pi.receivers, pi.applicationInfo, flags, state);
        pi.services = installedComponents(pi.services, pi.applicationInfo, flags, state);
        if ((flags & PackageManager.GET_PROVIDERS) != 0 && (generated & DIRECT_BOOT) != DIRECT_BOOT) {
            // Other component lists still use the caller's original boot flags.
            ProviderInfo[] allProviders = PackageInfoCommonUtils.generate(parsed,
                    (generated | DIRECT_BOOT) & ~(PackageManager.GET_ACTIVITIES | PackageManager.GET_RECEIVERS
                            | PackageManager.GET_SERVICES | PackageManager.GET_PERMISSIONS
                            | PackageManager.GET_CONFIGURATIONS), 0 /* userId */).providers;
            registerAuthorities(allProviders, authority);
            pi.providers = filterProviderBootState(allProviders, generated);
        } else {
            registerAuthorities(pi.providers, authority);
        }
        if (providerQuery) pi.providers = registeredProviders(pi.providers, flags);
        pi.providers = installedComponents(pi.providers, pi.applicationInfo, flags, state);
        pi.firstInstallTime = mInstallTime;
        pi.lastUpdateTime = mUpdateTime;
        return GmsSignatureSpoofing.maybeSpoofPackageInfo(this, pi, flags);
    }

    /**
     * The manifest's {@code android:requireContentUriPermissionFromCaller}, which the
     * system's PackageInfoUtils copies into each ActivityInfo but PackageInfoCommonUtils
     * omits. Activity starts enforce it (UriGrants.enforceRequiredContentUriPermission) and
     * applications read it from PackageManager.
     */
    private void requiredContentUriPermissions(ActivityInfo[] activities) {
        if (activities == null) return;
        java.util.Map<String, Integer> required = mRequiredContentUriPermissions;
        if (required == null) {
            // Set by the constructor; read once here for a package built without it.
            java.util.Map<String, Integer> values = new java.util.HashMap<>();
            for (ParsedActivity activity : parsed.getActivities()) {
                int value = activity.getRequireContentUriPermissionFromCaller();
                if (value != ActivityInfo.CONTENT_URI_PERMISSION_NONE) values.put(activity.getName(), value);
            }
            mRequiredContentUriPermissions = required = values.isEmpty()
                    ? java.util.Collections.emptyMap() : java.util.Collections.unmodifiableMap(values);
        }
        if (required.isEmpty()) return;
        for (ActivityInfo info : activities) {
            Integer value = info == null ? null : required.get(info.name);
            if (value != null) info.requireContentUriPermissionFromCaller = value;
        }
    }

    /** Apply installed state once, including provider startup and activity-options queries. */
    private <T extends ComponentInfo> T[] installedComponents(T[] components,
            ApplicationInfo application, long flags, PackageEnabledStore.State state) {
        if (components == null) return null;
        boolean includeDisabled = (flags & PackageManager.MATCH_DISABLED_COMPONENTS) != 0;
        boolean applicationMatches = matchesEnabledApplication(state, flags);
        int count = 0;
        for (T info : components) {
            component(info, application);
            int componentState = state.component(info.name);
            if (componentState != PackageManager.COMPONENT_ENABLED_STATE_DEFAULT) {
                info.enabled = componentState == PackageManager.COMPONENT_ENABLED_STATE_ENABLED;
            }
            if (includeDisabled || applicationMatches && info.enabled) components[count++] = info;
        }
        return count == components.length ? components
                : count == 0 ? null : Arrays.copyOf(components, count);
    }

    public ApplicationInfo applicationInfo(long flags) {
        return applicationInfo(flags, enabledState());
    }

    private ApplicationInfo applicationInfo(long flags, PackageEnabledStore.State state) {
        return packageInfo(flags & ~(PackageManager.GET_ACTIVITIES
                | PackageManager.GET_RECEIVERS | PackageManager.GET_SERVICES
                | PackageManager.GET_PROVIDERS | PackageManager.GET_PERMISSIONS
                | PackageManager.GET_CONFIGURATIONS), false, null, state).applicationInfo;
    }

    /** The activity named {@code className}, or null. */
    public ActivityInfo activityInfo(String className, long flags) {
        PackageInfo pi = packageInfo(flags | PackageManager.GET_ACTIVITIES);
        if (pi.activities != null) {
            for (ActivityInfo a : pi.activities) {
                if (a.name.equals(className)) {
                    return a;
                }
            }
        }
        return null;
    }

    /**
     * The Activity to launch: {@code requested}, or, for a package a launcher lists (one
     * with an enabled MAIN/LAUNCHER activity), the one
     * PackageManager.getLaunchIntentForPackage chooses: the first enabled MAIN/INFO
     * activity, else the first enabled MAIN/LAUNCHER one.
     */
    public ActivityInfo launcherActivity(String requested) {
        if (requested == null) {
            // A disabled launcher/alias can precede the app's active icon, and a secondary
            // launcher entry (Google's "Voice Search") can precede the app's INFO one. Use
            // one installed-state metadata snapshot and preserve manifest order. Only an
            // enabled LAUNCHER entry makes the package launchable (ADR 0028).
            ActivityInfo[] activities = packageInfo(PackageManager.GET_ACTIVITIES).activities;
            ActivityInfo launcher = first(mLauncherActivities, activities);
            if (launcher != null) {
                ActivityInfo info = first(mInfoActivities, activities);
                return info != null ? info : launcher;
            }
            throw new IllegalStateException(apkPath + " has no enabled MAIN/LAUNCHER activity;"
                    + " name one with --activity");
        }
        String name = qualify(requested);
        ActivityInfo a = activityInfo(name, 0);
        if (a == null) {
            throw new IllegalStateException(apkPath + " declares no activity " + name);
        }
        return a;
    }

    /** The first of {@code names}, in their order, among the enabled {@code activities}. */
    private static ActivityInfo first(List<String> names, ActivityInfo[] activities) {
        if (activities == null) return null;
        for (String name : names) {
            for (ActivityInfo activity : activities) {
                if (name.equals(activity.name)) return activity;
            }
        }
        return null;
    }

    private String qualify(String name) {
        if (name.startsWith(".")) {
            return packageName + name;
        }
        if (name.indexOf('.') < 0) {
            return packageName + "." + name;
        }
        return name;
    }

    /**
     * The activities whose intent filters match {@code intent}, as
     * PackageManager.queryIntentActivities answers (an explicit component matches itself).
     */
    public List<ResolveInfo> queryIntentActivities(Intent intent, String resolvedType,
            long flags) {
        List<ResolveInfo> result = new ArrayList<>();
        if (intent.getPackage() != null && !intent.getPackage().equals(packageName)) {
            return result;
        }
        ComponentName component = intent.getComponent();
        if (component != null) {
            if (component.getPackageName().equals(packageName)) {
                ActivityInfo a = activityInfo(component.getClassName(), flags);
                if (a != null) {
                    ResolveInfo ri = new ResolveInfo();
                    ri.activityInfo = a;
                    result.add(ri);
                }
            }
            return result;
        }
        List<ParsedActivity> declarations = parsed.getActivities();
        List<Match> matches = match(declarations, intent, resolvedType, flags);
        if (matches.size() > 1 && declarations.size() >= BATCH_METADATA_COMPONENTS) {
            addActivityMatches(result, matches, flags, false);
        } else {
            for (Match m : matches) {
                ActivityInfo a = activityInfo(m.name, flags);
                if (a != null) result.add(m.resolveInfo(flags, a, null));
            }
        }
        return result;
    }

    /**
     * The services whose intent filters match {@code intent} (an explicit component matches
     * itself), as PackageManager.queryIntentServices answers.
     */
    public List<ResolveInfo> queryIntentServices(Intent intent, String resolvedType,
            long flags) {
        List<ResolveInfo> result = new ArrayList<>();
        if (intent.getPackage() != null && !intent.getPackage().equals(packageName)) {
            return result;
        }
        ComponentName component = intent.getComponent();
        if (component != null) {
            ServiceInfo s = component.getPackageName().equals(packageName)
                    ? serviceInfo(component.getClassName(), flags) : null;
            if (s != null) {
                ResolveInfo ri = new ResolveInfo();
                ri.serviceInfo = s;
                result.add(ri);
            }
            return result;
        }
        var declarations = parsed.getServices();
        List<Match> matches = match(declarations, intent, resolvedType, flags);
        if (matches.size() > 1 && declarations.size() >= BATCH_METADATA_COMPONENTS) {
            addServiceMatches(result, matches, flags);
        } else {
            for (Match m : matches) {
                ServiceInfo s = serviceInfo(m.name, flags);
                if (s != null) result.add(m.resolveInfo(flags, null, s));
            }
        }
        return result;
    }

    /**
     * The manifest receivers {@code intent} reaches: the explicit component, or the ones
     * whose intent filters match it (PackageManager.queryBroadcastReceivers).
     */
    public List<ResolveInfo> queryIntentReceivers(Intent intent, String resolvedType,
            long flags) {
        List<ResolveInfo> result = new ArrayList<>();
        if (intent.getPackage() != null && !intent.getPackage().equals(packageName)) {
            return result;
        }
        ComponentName component = intent.getComponent();
        if (component != null) {
            ActivityInfo a = component.getPackageName().equals(packageName)
                    ? receiverInfo(component.getClassName(), flags) : null;
            if (a != null) {
                ResolveInfo ri = new ResolveInfo();
                ri.activityInfo = a;
                result.add(ri);
            }
            return result;
        }
        List<ParsedActivity> declarations = parsed.getReceivers();
        List<Match> matches = match(declarations, intent, resolvedType, flags);
        if (matches.size() > 1 && declarations.size() >= BATCH_METADATA_COMPONENTS) {
            addActivityMatches(result, matches, flags, true);
        } else {
            for (Match m : matches) {
                ActivityInfo a = receiverInfo(m.name, flags);
                if (a != null) result.add(m.resolveInfo(flags, a, null));
            }
        }
        return result;
    }

    /** Generate one family and enabled-state snapshot per batched query, never retain it. */
    private void addActivityMatches(List<ResolveInfo> result, List<Match> matches,
            long flags, boolean receivers) {
        PackageEnabledStore.State state = enabledState();
        Map<String, ActivityInfo> snapshot = firstComponents(receivers
                ? packageInfo(flags | PackageManager.GET_RECEIVERS, false, null, state).receivers
                : packageInfo(flags | PackageManager.GET_ACTIVITIES, false, null, state).activities);
        for (Match m : matches) {
            ActivityInfo template = snapshot.get(m.name);
            if (template == null) continue;
            ActivityInfo a = new ActivityInfo(template);
            // The framework copy constructor shares this generated mutable set.
            a.setKnownActivityEmbeddingCerts(template.getKnownActivityEmbeddingCerts());
            if (!result.isEmpty()) a.applicationInfo = applicationInfo(flags, state);
            result.add(m.resolveInfo(flags, a, null));
        }
    }

    private void addServiceMatches(List<ResolveInfo> result, List<Match> matches, long flags) {
        PackageEnabledStore.State state = enabledState();
        Map<String, ServiceInfo> snapshot = firstComponents(
                packageInfo(flags | PackageManager.GET_SERVICES, false, null, state).services);
        for (Match m : matches) {
            ServiceInfo template = snapshot.get(m.name);
            if (template == null) continue;
            ServiceInfo s = new ServiceInfo(template);
            // Keep independently generated application/library metadata per result.
            if (!result.isEmpty()) s.applicationInfo = applicationInfo(flags, state);
            result.add(m.resolveInfo(flags, null, s));
        }
    }

    private static <T extends ComponentInfo> Map<String, T> firstComponents(T[] components) {
        Map<String, T> result = new HashMap<>();
        if (components != null) {
            // Match the single-component getters: the first declaration remaining
            // after boot/enabled filtering wins, including duplicate names.
            for (T component : components) result.putIfAbsent(component.name, component);
        }
        return result;
    }

    /** The service named {@code className}, or null. */
    public ServiceInfo serviceInfo(String className, long flags) {
        PackageInfo pi = packageInfo(flags | PackageManager.GET_SERVICES);
        if (pi.services != null) {
            for (ServiceInfo s : pi.services) {
                if (s.name.equals(className)) return s;
            }
        }
        return null;
    }

    /** The manifest receiver named {@code className}, or null. */
    public ActivityInfo receiverInfo(String className, long flags) {
        PackageInfo pi = packageInfo(flags | PackageManager.GET_RECEIVERS);
        if (pi.receivers != null) {
            for (ActivityInfo a : pi.receivers) {
                if (a.name.equals(className)) return a;
            }
        }
        return null;
    }

    /**
     * The content providers whose intent filters match {@code intent}
     * (PackageManager.queryIntentContentProviders: DocumentsProvider discovery, for one).
     */
    public List<ResolveInfo> queryIntentContentProviders(Intent intent, String resolvedType,
            long flags) {
        List<ResolveInfo> result = new ArrayList<>();
        if (intent.getPackage() != null && !intent.getPackage().equals(packageName)) {
            return result;
        }
        ComponentName component = intent.getComponent();
        List<ProviderInfo> providers = providers(flags);
        if (component != null) {
            if (component.getPackageName().equals(packageName)) {
                for (ProviderInfo p : providers) {
                    if (p.name.equals(component.getClassName())) {
                        ResolveInfo ri = new ResolveInfo();
                        ri.providerInfo = p;
                        result.add(ri);
                    }
                }
            }
            return result;
        }
        for (Match m : match(parsed.getProviders(), intent, resolvedType, flags)) {
            for (ProviderInfo p : providers) {
                if (!p.name.equals(m.name)) continue;
                ResolveInfo ri = m.resolveInfo(flags, null, null);
                ri.providerInfo = p;
                result.add(ri);
                break;
            }
        }
        return result;
    }

    /**
     * The registered providers, with the first declaration of each component owning
     * its process, authorities and metadata (ComponentResolver.addProvider). Keep this
     * common to bind, publication and PackageManager's authority/component queries.
     */
    public List<ProviderInfo> providers(long flags) {
        return providerList(flags, null);
    }

    ProviderInfo providerForAuthority(String authority, long flags) {
        for (ProviderInfo info : providerList(flags, authority)) {
            if (ContentProviders.hasAuthority(info, authority)) return info;
        }
        return null;
    }

    private List<ProviderInfo> providerList(long flags, String authority) {
        PackageInfo pi = packageInfo(flags | PackageManager.GET_PROVIDERS, true, authority, enabledState());
        List<ProviderInfo> result = new ArrayList<>();
        if (pi.providers != null) Collections.addAll(result, pi.providers);
        return result;
    }

    /**
     * ComponentResolver.addProvidersLocked registers a package's providers in manifest
     * order: each authority belongs to the first declaration that names it, a later one
     * keeps only the authorities still free and logs "Skipping provider name ...", and
     * one left with none stays a registered component with a null authority (the
     * ParsedProvider keeps its declared authorities; registerAuthorities rewrites the
     * generated ProviderInfo, so PackageInfo shows the same), so
     * queryContentProviders never binds it. Done on the parsed declarations, before
     * enabled and direct-boot filtering, as registration happens at scan time; computed
     * once, so the warning is logged once per parsed package. Authorities shared with
     * another package are not resolved here: ContentProviders rejects that ambiguity
     * instead of picking an owner by install order. Use the same
     * first-declaration-per-class rule as the provider queries and index.
     */
    private Map<String, ProviderClaim> providerAuthorities() {
        Map<String, ProviderClaim> result = mProviderAuthorities;
        if (result != null) return result;
        synchronized (this) {
            if (mProviderAuthorities == null) {
                Map<String, ProviderClaim> claims = new HashMap<>();
                Set<String> registered = new HashSet<>();
                Set<String> components = new HashSet<>();
                for (ParsedProvider provider : parsed.getProviders()) {
                    String authorities = provider.getAuthority();
                    if (!components.add(provider.getName()) || authorities == null) continue;
                    String first = null;
                    StringBuilder others = null;
                    boolean skipped = false;
                    String[] names = authorities.split(";");
                    for (int i = 0; i < names.length; i++) {
                        String name = names[i];
                        if (!registered.add(name)) {
                            skipped = true;
                            android.util.Log.w("PackageManager", "Skipping provider name " + name
                                    + " (in package " + packageName + "): name already used by "
                                    + packageName);
                            continue;
                        }
                        if (i == 0) {
                            first = name;
                        } else {
                            if (others == null) others = new StringBuilder(name);
                            else others.append(';').append(name);
                        }
                    }
                    claims.put(provider.getName(), new ProviderClaim(first,
                            others == null ? null : others.toString(), skipped));
                }
                mProviderAuthorities = claims;
            }
            return mProviderAuthorities;
        }
    }

    /**
     * Gives generated provider infos the authorities registration left them
     * (providerAuthorities()).
     *
     * <p>For a syncable provider Android maps the first authority to the class record
     * and maps the aliases to a non-syncable copy that retains the first authority
     * if registered. Binding uses the class view; authority lookups select
     * the record registered under the requested authority.
     */
    private void registerAuthorities(ProviderInfo[] providers, String authority) {
        if (providers == null) return;
        Map<String, ProviderClaim> claims = providerAuthorities();
        Set<String> components = new HashSet<>();
        for (ProviderInfo info : providers) {
            if (!components.add(info.name) || info.authority == null) continue;
            ProviderClaim claim = claims.get(info.name);
            String first = claim.first();
            String registeredAuthorities = claim.others() == null ? first
                    : first == null ? claim.others() : first + ";" + claim.others();
            if (info.isSyncable) {
                boolean classRecord = authority == null || authority.equals(first);
                info.authority = classRecord ? first : registeredAuthorities;
                info.isSyncable = classRecord;
            } else if (claim.skipped()) {
                info.authority = registeredAuthorities;
            }
        }
    }

    private static ProviderInfo[] filterProviderBootState(ProviderInfo[] providers, long flags) {
        if (providers == null) return null;
        int count = 0;
        for (ProviderInfo info : providers) {
            long state = info.directBootAware ? PackageManager.MATCH_DIRECT_BOOT_AWARE
                    : PackageManager.MATCH_DIRECT_BOOT_UNAWARE;
            if ((flags & state) != 0) providers[count++] = info;
        }
        return count == 0 ? null : count == providers.length ? providers : Arrays.copyOf(providers, count);
    }

    /**
     * The registered providers: the first declaration of each component, including one
     * left without an authority (ComponentResolver registers the component before its
     * authorities), filtered by boot state.
     */
    private static ProviderInfo[] registeredProviders(ProviderInfo[] providers, long flags) {
        if (providers == null) return null;
        Set<String> components = new HashSet<>();
        int count = 0;
        for (ProviderInfo info : providers) {
            if (!components.add(info.name)) continue;
            long bootState = info.directBootAware ? PackageManager.MATCH_DIRECT_BOOT_AWARE
                    : PackageManager.MATCH_DIRECT_BOOT_UNAWARE;
            if ((flags & bootState) != 0) providers[count++] = info;
        }
        return count == providers.length ? providers : Arrays.copyOf(providers, count);
    }

    /** A component whose intent filter matched, and how. */
    private static final class Match {
        final String name;
        final IntentFilter filter;
        final ParsedIntentInfo info;
        final int match;

        Match(String name, IntentFilter filter, ParsedIntentInfo info, int match) {
            this.name = name;
            this.filter = filter;
            this.info = info;
            this.match = match;
        }

        ResolveInfo resolveInfo(long flags, ActivityInfo activity, ServiceInfo service) {
            ResolveInfo ri = new ResolveInfo();
            ri.activityInfo = activity;
            ri.serviceInfo = service;
            if ((flags & PackageManager.GET_RESOLVED_FILTER) != 0) {
                ri.filter = new IntentFilter(filter);
            }
            ri.match = match;
            ri.priority = filter.getPriority();
            ri.isDefault = filter.hasCategory(Intent.CATEGORY_DEFAULT);
            // A browser's filter (ComponentResolver): App Links resolution keeps browsers apart.
            ri.handleAllWebDataURI = filter.handleAllWebDataURI();
            ri.labelRes = info.getLabelRes();
            ri.nonLocalizedLabel = info.getNonLocalizedLabel();
            ri.icon = info.getIcon();
            ri.iconResourceId = info.getIcon();
            return ri;
        }
    }

    /**
     * The components whose intent filters match {@code intent}, the first matching filter of
     * each, as PackageManagerService's IntentResolver matches them ({@code
     * MATCH_DEFAULT_ONLY}: only filters with CATEGORY_DEFAULT).
     */
    private static List<Match> match(List<? extends ParsedComponent> components,
            Intent intent, String resolvedType, long flags) {
        List<Match> result = new ArrayList<>();
        String type = resolvedType != null ? resolvedType : intent.getType();
        boolean defaultOnly = (flags & PackageManager.MATCH_DEFAULT_ONLY) != 0;
        for (ParsedComponent c : components) {
            for (ParsedIntentInfo info : c.getIntents()) {
                IntentFilter filter = info.getIntentFilter();
                if (defaultOnly && !filter.hasCategory(Intent.CATEGORY_DEFAULT)) continue;
                int match = filter.match(intent.getAction(), type, intent.getScheme(),
                        intent.getData(), intent.getCategories(), "gesher");
                if (match < 0) continue;
                result.add(new Match(c.getName(), filter, info, match));
                break;
            }
        }
        return result;
    }

    /** What installing gives a package beyond its manifest: paths, uid, data, enabled. */
    private void installed(ApplicationInfo ai, PackageEnabledStore.State state, long flags) {
        ai.sourceDir = apkPath;
        ai.publicSourceDir = apkPath;
        if (ai.processName == null) {
            ai.processName = packageName;
        }
        ai.uid = mUid;
        ai.enabledSetting = state.application();
        ai.enabled = state.application() == PackageManager.COMPONENT_ENABLED_STATE_ENABLED
                || state.application() == PackageManager.COMPONENT_ENABLED_STATE_DEFAULT && parsed.isEnabled()
                || state.application() == PackageManager.COMPONENT_ENABLED_STATE_DISABLED_UNTIL_USED
                    && (flags & PackageManager.MATCH_DISABLED_UNTIL_USED_COMPONENTS) != 0;
        // PackageParser2 returns a ParsedPackage, before PackageImpl.hideAsFinal
        // fills its cached ApplicationInfo flags. Derive all manifest flags using
        // the same AOSP helpers; restoring individual flags leaves heap, network,
        // native-library and storage policy absent from ordinary app initialization.
        // Keep the installed/state flags generated above and our actual-DEX gate.
        ai.flags = (ai.flags | AppInfoUtils.appInfoFlags(parsed))
                & ~ApplicationInfo.FLAG_HAS_CODE;
        ai.privateFlags |= AppInfoUtils.appInfoPrivateFlags(parsed);
        if (!defaultsToDeviceProtectedStorage()) {
            // Parsed manifest flags have not passed AOSP's system-package scan policy.
            // The published default flag and all directory preparation must agree.
            ai.privateFlags &= ~ApplicationInfo.PRIVATE_FLAG_DEFAULT_TO_DEVICE_PROTECTED_STORAGE;
        }
        ai.flags |= ApplicationInfo.FLAG_INSTALLED;
        if (mSystemAddon) {
            ai.flags |= ApplicationInfo.FLAG_SYSTEM;
            ai.privateFlags |= ApplicationInfo.PRIVATE_FLAG_PRIVILEGED;
        }
        if (mHasCode) {
            // As installed packages carry it: LoadedApk loads code only with it.
            ai.flags |= ApplicationInfo.FLAG_HAS_CODE;
        }
        // privateFlagsExt comes from PackageImpl's mBaseAppInfoPrivateFlagsExt, also set only
        // in hideAsFinal (assignDerivedFields2), so it was 0 here: an application's
        // android:enableOnBackInvokedCallback="true" (PRIVATE_FLAG_EXT_ENABLE_ON_BACK_INVOKED_CALLBACK)
        // was dropped and WindowOnBackInvokedDispatcher logged "OnBackInvokedCallback is not
        // enabled for the application". The same derivation, from the parsed manifest
        // (the attributions bit is left as PackageInfoCommonUtils.generate set it for the flags).
        ai.privateFlagsExt |= AppInfoUtils.appInfoPrivateFlagsExt(parsed,
                false /* not allowlisted for hidden APIs */)
                & ~ApplicationInfo.PRIVATE_FLAG_EXT_ATTRIBUTIONS_ARE_USER_VISIBLE;
        ai.dataDir = dataDir();
        ai.credentialProtectedDataDir = credentialProtectedDataDir();
        ai.deviceProtectedDataDir = deviceProtectedDataDir();
        ai.nativeLibraryDir = nativeLibraryDir();
        ai.primaryCpuAbi = mPrimaryCpuAbi;

        // A long-lived PM record must not publish a stale graph after XML/jar updates:
        // the registry's snapshot is checked against the files' metadata and the graph
        // comes from it, without reading or hashing again while they are unchanged.
        // Ordinary packages keep the cheap immutable empty graph path.
        try {
            SharedLibraryGraph graph = SharedLibraryRegistry.usesNone(parsed) ? sharedLibraries
                    : SharedLibraryRegistry.resolve(parsed);
            graph.apply(ai);
        } catch (IOException invalidLibrary) {
            throw new IllegalStateException("shared libraries changed for " + packageName, invalidLibrary);
        }
    }

    private static void component(ComponentInfo c, ApplicationInfo ai) {
        c.applicationInfo = ai;
        c.packageName = ai.packageName;
        if (c.processName == null) {
            c.processName = ai.processName;
        }
    }

    /** Whether the APK carries code: a classes.dex. */
    private static boolean hasDex(String apkPath) {
        try (java.util.zip.ZipFile zip = new java.util.zip.ZipFile(apkPath)) {
            return zip.getEntry("classes.dex") != null;
        } catch (java.io.IOException e) {
            return false;
        }
    }

    private static String env(String name, String fallback) {
        String v = System.getenv(name);
        return v == null || v.isEmpty() ? fallback : v;
    }
}
