/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.app.IActivityManager;
import android.app.IActivityTaskManager;
import android.app.INotificationManager;
import android.app.IUiModeManager;
import android.app.IUiModeManagerCallback;
import android.app.UiModeManager;
import android.content.ContentResolver;
import android.content.Context;
import android.content.IContentService;
import android.content.pm.IPackageManager;
import android.content.pm.UserInfo;
import android.content.res.Configuration;
import android.graphics.Point;
import android.hardware.OverlayProperties;
import android.hardware.display.IDisplayManager;
import android.hardware.display.IDisplayManagerCallback;
import android.hardware.input.IInputManager;
import android.os.IBinder;
import android.os.IServiceManager;
import android.os.IUserManager;
import android.os.Service;
import android.os.ServiceManager;
import android.os.ServiceWithMetadata;
import android.os.storage.DiskInfo;
import android.os.storage.IStorageManager;
import android.os.storage.StorageManager;
import android.os.storage.StorageVolume;
import android.os.storage.VolumeInfo;
import android.os.storage.VolumeRecord;
import android.view.Display;
import android.view.DisplayInfo;
import android.view.IWindowManager;

import com.android.internal.view.IInputMethodManager;

import com.gesher.app.DeviceProfile;
import com.gesher.app.input.VirtualKeyboard;

import java.lang.reflect.Field;
import java.util.Collection;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.TreeMap;

/**
 * The system services an app process looks up through {@link ServiceManager}, as
 * stand-ins (Ravenwood's RavenwoodSystemServer does the same for its tests). Each
 * overrides only what the headless lifecycle calls; see {@link StandIn} for the rest.
 *
 * <p>{@link SystemServer} registers them with servicemanager, for app processes to reach
 * over Binder; {@link #installInProcess} serves them in the app's own process instead,
 * with no binder driver (gesher-app's single-process mode).
 */
public final class Services {
    private Services() {
    }

    /** The services {@link #create} made last: for the system server's own use. */
    static final class Created {
        final PackageManagerService pm;
        final ActivityTaskManagerService atm;
        final ActivityManagerService am;
        final ClipboardService clipboard;
        final UsbService usb;
        AccountManagerService accounts;
        AppWidgetService widgets;
        final Map<String, IBinder> services;

        Created(PackageManagerService pm, ActivityTaskManagerService atm,
                ActivityManagerService am, ClipboardService clipboard, UsbService usb,
                Map<String, IBinder> services) {
            this.pm = pm;
            this.atm = atm;
            this.am = am;
            this.clipboard = clipboard;
            this.usb = usb;
            this.services = services;
        }
    }

    static volatile Created sLast;

    /** The services, by name, for the given packages. */
    public static Map<String, IBinder> create(Collection<ApkPackage> packages) {
        return create(packages, true);
    }

    /** Stand-in services share no persistent account or enabled-state policy with the real device. */
    public static Map<String, IBinder> createInProcess(Collection<ApkPackage> packages) {
        return create(packages, false);
    }

    /** Trusted standalone startup: admit the actual APK before selecting the VM identity. */
    public static InProcessApplication createInProcess(ApkPackage pkg) {
        if (Zygote.nativeHasCohostPermissionScope()) {
            int uid = android.os.Process.myUid();
            if (uid < android.os.Process.FIRST_APPLICATION_UID
                    || !Zygote.nativeCohostOwnsApk(Zygote.windowsPath(pkg.apkPath))) {
                throw new SecurityException("The contained APK does not match the host admission");
            }
            pkg.assignUid(uid);
            android.permission.PermissionManager.disablePermissionCache();
            android.permission.PermissionManager.disablePackageNamePermissionCache();
            return new InProcessApplication(pkg,
                    new PackageManagerService(java.util.List.of(pkg), false, true));
        }
        return new InProcessApplication(pkg,
                new PackageManagerService(java.util.List.of(pkg), false));
    }

    private static Map<String, IBinder> create(Collection<ApkPackage> packages, boolean persistentAccounts) {
        return create(new PackageManagerService(packages, persistentAccounts), persistentAccounts).services;
    }

    static Created create(PackageManagerService pm, boolean persistentAccounts) {
        return create(pm, persistentAccounts, new PermissionRequests(pm));
    }

    static Created create(PackageManagerService pm, boolean persistentAccounts,
            PermissionRequests permissionRequests) {
        Map<String, IBinder> services = new LinkedHashMap<>();
        ActivityTaskManagerService atm = new ActivityTaskManagerService(pm, permissionRequests);
        pm.attachInstallSourceCallers(atm);
        NotificationManagerService notifications = new NotificationManagerService();
        ActivityManagerService am = new ActivityManagerService(atm, pm, notifications);
        ClipboardService clipboard = new ClipboardService(atm, pm);
        UsbService usb = new UsbService(am.callers(), pm, am);
        Created created = new Created(pm, atm, am, clipboard, usb, services);
        sLast = created;
        if (SystemServer.isProtectedDevice()) {
            ProtectedCameraPolicy camera = new ProtectedCameraPolicy(pm);
            ProtectedNfcPolicy nfc = new ProtectedNfcPolicy(pm, atm);
            if (!Zygote.nativeAttachCapturePermissionPolicy((uid, kind, high, low, session, tag) -> {
                if (kind == Zygote.CapturePolicy.MICROPHONE) {
                    return pm.checkUidPermission(android.Manifest.permission.RECORD_AUDIO, uid)
                            == android.content.pm.PackageManager.PERMISSION_GRANTED;
                }
                if (ProtectedNfcPolicy.handles(kind)) return nfc.allowed(uid, kind, high, low, session);
                if (kind == Zygote.CapturePolicy.CAMERA_RESET) nfc.reset();
                return camera.installed(uid, kind, high, low, session, tag, am);
            })) {
                SystemServer.log("The protected capture permission channel is unavailable");
                // Also in logcat: without it camera, microphone and NFC sessions are refused.
                android.util.Log.w("CapturePolicy",
                        "The protected capture permission channel is unavailable");
            }
        }
        services.put("uri_grants", StandIn.of(android.app.IUriGrantsManager.class,
                new UriGrantsManagerService(pm, atm, am)).asBinder());
        services.put("package", StandIn.of(IPackageManager.class, pm).asBinder());
        services.put(Context.ACTIVITY_SERVICE,
                StandIn.of(IActivityManager.class, am).asBinder());
        services.put(Context.ACTIVITY_TASK_SERVICE,
                StandIn.of(IActivityTaskManager.class, atm).asBinder());
        AlertWindowPolicy alerts = new AlertWindowPolicy(pm, atm);
        services.put(AlertWindowPolicy.NAME, alerts);
        WindowManagerService wm = new WindowManagerService();
        services.put(Context.WINDOW_SERVICE,
                StandIn.of(IWindowManager.class, wm).asBinder());
        services.put(Context.DISPLAY_SERVICE,
                StandIn.of(IDisplayManager.class, new DisplayManager()).asBinder());
        services.put(Context.USER_SERVICE,
                StandIn.of(IUserManager.class, new UserManager()).asBinder());
        services.put(Context.RESTRICTIONS_SERVICE,
                StandIn.of(android.content.IRestrictionsManager.class,
                        new ApplicationRestrictionsService()).asBinder());
        java.io.File sharedBlobs = persistentAccounts
                ? new java.io.File(android.os.Environment.getDataDirectory(), "system/gesher-blobs")
                : null;
        services.put(Context.BLOB_STORE_SERVICE,
                new BlobStoreService(pm, am.callers(), sharedBlobs).asBinder());
        services.put(Context.ROLLBACK_SERVICE,
                StandIn.of(android.content.rollback.IRollbackManager.class,
                        new RollbackManagerService(pm, atm)).asBinder());
        // input: InputManagerService with the virtual keyboard (docs/input.md): its device
        // and key character map (Generic.kcm), for KeyEvent.getUnicodeChar, the text
        // views' key listeners and VelocityTracker.
        services.put(Context.INPUT_SERVICE, StandIn.of(IInputManager.class,
                new VirtualKeyboard.InputManager()).asBinder());
        // No StandIn proxy: IAudioService's methods name android.bluetooth.BluetoothDevice,
        // which framework.jar does not have (a Proxy resolves every method's types).
        // AudioService.java: volumes, ringer mode, audio focus (docs/media.md).
        AudioService audio = new AudioService();
        services.put(Context.AUDIO_SERVICE,
                new com.gesher.server.stub.IAudioServiceStub(audio));
        services.put(Context.MEDIA_SESSION_SERVICE, StandIn.of(
                android.media.session.ISessionManager.class, new MediaSessionService(audio)).asBinder());
        services.put(Context.MEDIA_ROUTER_SERVICE, StandIn.of(android.media.IMediaRouterService.class,
                new MediaRouterService(audio, am.callers())).asBinder());
        // content: observers, and apps' sync adapters (SyncManager).
        SyncManager sync = new SyncManager(am, pm);
        services.put(ContentResolver.CONTENT_SERVICE_NAME,
                StandIn.of(IContentService.class, new ContentService(sync)).asBinder());
        // input_method: Windows' text input (docs/input.md "Text input", ADR 0039).
        services.put(Context.INPUT_METHOD_SERVICE, StandIn.of(IInputMethodManager.class,
                new InputMethodManagerService()).asBinder());
        services.put(Context.TEXT_SERVICES_MANAGER_SERVICE, StandIn.of(
                com.android.internal.textservice.ITextServicesManager.class,
                new TextServicesManagerService(am, pm)).asBinder());
        services.put(Context.NOTIFICATION_SERVICE,
                StandIn.of(INotificationManager.class, notifications).asBinder());
        UiModeManagerService uiMode = new UiModeManagerService(pm, atm, persistentAccounts);
        services.put(Context.UI_MODE_SERVICE,
                StandIn.of(IUiModeManager.class, uiMode).asBinder());
        // mount: the private data volume and its emulated shared view at
        // $ANDROID_DATA/media/0. Both describe the same host filesystem.
        services.put("mount", StandIn.of(IStorageManager.class, new StorageService()).asBinder());
        // What real apps fetch as they start (docs/e2e.md): without these getSystemService
        // answers null.
        services.put(Context.POWER_SERVICE, StandIn.of(android.os.IPowerManager.class,
                new PowerManagerService(am)).asBinder());
        // DeviceIdleManager is also PowerExemptionManager's constructor dependency.
        // Register the real Binder stub in both in-process and system-server modes.
        // Its user allowlist is the Control Center's battery optimization switch.
        services.put(Context.DEVICE_IDLE_CONTROLLER, StandIn.of(android.os.IDeviceIdleController.class,
                new DeviceIdleController(pm.powerAllowlist(), pm, am.callers())).asBinder());
        services.put(Context.THERMAL_SERVICE, StandIn.of(android.os.IThermalService.class,
                new DeviceServices.ThermalService()).asBinder());
        services.put(Context.ALARM_SERVICE, StandIn.of(android.app.IAlarmManager.class,
                new AlarmManagerService(am, pm)).asBinder());
        services.put(Context.APP_OPS_SERVICE, StandIn.of(
                com.android.internal.app.IAppOpsService.class,
                pm.appOps()).asBinder());
        services.put("permission_checker", StandIn.of(android.permission.IPermissionChecker.class,
                new AppOpsPermissionChecker(pm)).asBinder());
        // StatusBarManager (TileService.requestListeningState, requestAddTileService).
        services.put(Context.STATUS_BAR_SERVICE, StandIn.of(
                com.android.internal.statusbar.IStatusBarService.class,
                new StatusBarService(pm, atm)).asBinder());
        // appwidget: App Widgets (docs/app-widgets.md, ADR 0098); hosts and widgets persist
        // on the device, not in a single-process run.
        AppWidgetService widgets = new AppWidgetService(pm,
                AppWidgetService.serverEnvironment(am, atm, pm), persistentAccounts
                        ? new java.io.File(android.os.Environment.getDataDirectory(), "system/appwidgets.xml")
                        : null);
        created.widgets = widgets;
        pm.onPackageEvent(event -> {
            android.net.Uri data = event.getData();
            String name = data == null ? null : data.getSchemeSpecificPart();
            if (name == null) return;
            String action = event.getAction();
            if (android.content.Intent.ACTION_PACKAGE_ADDED.equals(action)
                    || android.content.Intent.ACTION_PACKAGE_CHANGED.equals(action)) {
                widgets.packageChanged(name);
            } else if (android.content.Intent.ACTION_PACKAGE_FULLY_REMOVED.equals(action)) {
                widgets.packageRemoved(name);
            }
        });
        atm.onActivityEnded(widgets::activityEnded);
        am.setBoundWidgetPackages(widgets::hasBoundWidgets);
        services.put(Context.APPWIDGET_SERVICE, StandIn.of(
                com.android.internal.appwidget.IAppWidgetService.class, widgets).asBinder());
        // webviewupdate: the built-in WebView provider's package (WebView2, docs/webview.md).
        services.put(WebViewUpdateService.NAME, StandIn.of(android.webkit.IWebViewUpdateService.class,
                new WebViewUpdateService(pm)).asBinder());
        services.put(Context.SEARCH_SERVICE, StandIn.of(android.app.ISearchManager.class,
                new SearchManagerService(pm, am.callers())).asBinder());
        services.put(Context.SPEECH_RECOGNITION_SERVICE, new SpeechRecognitionManagerService(am, atm, pm));
        // The camera image-picker setting's question and file picker (docs/devices.md).
        services.put(CameraSourceService.NAME, new CameraSourceService(am));
        services.put(Context.CLIPBOARD_SERVICE, StandIn.of(android.content.IClipboard.class,
                clipboard).asBinder());
        // content://media: MediaStore over the shared volume (docs/media-provider.md).
        try {
            MediaStoreProvider.create(am, pm, persistentAccounts
                    ? new java.io.File(android.os.Environment.getDataDirectory(), "system/media")
                    : null);
        } catch (RuntimeException | LinkageError e) {
            // Without it the authority stays unknown, as before; nothing pretends to index.
            SystemServer.log("media: provider unavailable: " + e);
        }
        // print (docs/print.md): FEATURE_PRINTING means the runtime has the Windows
        // print bridge, even with no default printer. Without the native bridge,
        // PrintManager never asks for the service.
        if (PrintManagerService.supported()) {
            PrintManagerService print = new PrintManagerService(am,
                    new java.io.File(android.os.Environment.getDataDirectory(), "system/print"),
                    new WindowsPrint());
            atm.attachPrint(print);
            services.put(Context.PRINT_SERVICE, StandIn.of(android.print.IPrintManager.class,
                    print).asBinder());
        }
        // Construct the network provider before jobs subscribe to its changes.
        ConnectivityService connectivity = new ConnectivityService(pm, atm);
        services.put(Context.CONNECTIVITY_SERVICE, connectivity);  // docs/network.md
        // content://downloads: DownloadManager's provider and downloader (docs/downloads.md).
        try {
            DownloadProvider.create(am, pm, connectivity, persistentAccounts
                    ? new java.io.File(android.os.Environment.getDataDirectory(), "system/downloads")
                    : null);
        } catch (RuntimeException | LinkageError e) {
            // Without it the authority stays unknown, as before; nothing pretends to download.
            SystemServer.log("downloads: provider unavailable: " + e);
        }
        // Device state from Windows (devsvc track, ADR 0038): jobs, the battery.
        services.put(Context.JOB_SCHEDULER_SERVICE, StandIn.of(android.app.job.IJobScheduler.class,
                new JobSchedulerService(am, atm, pm, connectivity)).asBinder());
        services.put("batteryproperties", StandIn.of(android.os.IBatteryPropertiesRegistrar.class,
                new BatteryService(am).properties()).asBinder());
        // No StandIn proxy: IBatteryStats names android.bluetooth and android.telephony
        // classes framework.jar does not have (as IAudioService above).
        services.put(android.os.BatteryStats.SERVICE_NAME,
                new com.gesher.server.stub.IBatteryStatsStub(new BatteryService.Stats()));
        // Keep UsbManager available even when the Windows USB host is unavailable.
        services.put(Context.USB_SERVICE, StandIn.of(android.hardware.usb.IUsbManager.class,
                usb).asBinder());
        // A device without a vibrator (hwsvc2, ADR 0051).
        services.put(Context.VIBRATOR_MANAGER_SERVICE, StandIn.of(
                android.os.IVibratorManagerService.class, new VibratorManagerService()).asBinder());
        // Devices (docs/devices.md): location over Windows' location service.
        LocationManagerService location = new LocationManagerService(pm, am);
        services.put(Context.LOCATION_SERVICE, StandIn.of(android.location.ILocationManager.class,
                location).asBinder());
        // CountryDetector: Windows' "Country or region" as the locale source
        // (CountryDetectorService); no network, SIM or location-based country.
        services.put(Context.COUNTRY_DETECTOR, StandIn.of(android.location.ICountryDetector.class,
                new CountryDetectorService(WindowsCountry.create())).asBinder());
        services.put(com.gesher.net.IWindowsWifi.NAME,
                new WifiService(am, atm, pm, location::isLocationEnabled));
        // Bluetooth (docs/bluetooth.md): Windows' radio, its broadcasts and discovery. The
        // android.bluetooth classes run scans, GATT and sockets in the app's process.
        services.put(BluetoothManagerService.NAME, new BluetoothManagerService(am, pm));
        services.put(Context.LOCALE_SERVICE, StandIn.of(android.app.ILocaleManager.class, new LocaleManagerService(am, atm, pm)).asBinder());  // locale track, ADR 0049
        // Apps on API 34+ expect this manager to exist even when no grammatical
        // gender is configured. Windows supplies no system-wide preference;
        // personalization remains explicitly unsupported rather than silently saved.
        services.put(Context.GRAMMATICAL_INFLECTION_SERVICE, StandIn.of(android.app.IGrammaticalInflectionManager.class,
                new android.app.IGrammaticalInflectionManager.Default() {
                    private void user(int userId) {
                        if (userId != 0) throw new SecurityException("Only grammatical user 0 is supported");
                    }
                    private void unspecified(int gender) {
                        if (gender < 0 || gender > 3) throw new IllegalArgumentException("Unknown grammatical gender");
                        if (gender != Configuration.GRAMMATICAL_GENDER_NOT_SPECIFIED) {
                            throw new UnsupportedOperationException("Grammatical gender personalization is unavailable");
                        }
                    }
                    @Override public void setRequestedApplicationGrammaticalGender(String name, int userId, int gender) {
                        user(userId);
                        am.callers().requirePackage(name);
                        if (pm.get(name) == null && !("android".equals(name) && am.callers().isSystem())) {
                            throw new IllegalArgumentException("Unknown grammatical package");
                        }
                        unspecified(gender);
                    }
                    @Override public void setSystemWideGrammaticalGender(int gender, int userId) {
                        user(userId);
                        if (!am.callers().isSystem()) throw new SecurityException("System grammatical setting requires host authority");
                        unspecified(gender);
                    }
                    @Override public int getSystemGrammaticalGender(android.content.AttributionSource source, int userId) {
                        user(userId); return Configuration.GRAMMATICAL_GENDER_NOT_SPECIFIED;
                    }
                    @Override public int peekSystemGrammaticalGenderByUserId(android.content.AttributionSource source, int userId) {
                        user(userId); return Configuration.GRAMMATICAL_GENDER_NOT_SPECIFIED;
                    }
                }).asBinder());
        // Accounts: those an installed authenticator added (apps' own, microG's Google
        // accounts), through their authenticators. Sync settings left for the Google
        // account Gesher once reported without an authenticator are retired (#335).
        AccountManagerService accounts = new AccountManagerService(am, pm, persistentAccounts);
        created.accounts = accounts;
        accounts.setSyncRetirement(sync::accountsRemoved);
        accounts.retireSyntheticAccountResidue();
        services.put(Context.ACCOUNT_SERVICE, StandIn.of(android.accounts.IAccountManager.class,
                accounts).asBinder());
        sync.start(accounts::syncableAccounts, accounts::canAccessAccount);
        // System services queried by crash reporters (ACRA) and common apps (e.g. F-Droid).
        services.put(Context.DROPBOX_SERVICE, StandIn.of(
                com.android.internal.os.IDropBoxManagerService.class,
                new DeviceServices.DropBoxManagerService()).asBinder());
        DesktopUsageStatsService usageStats = new DesktopUsageStatsService(pm, am.callers(),
                persistentAccounts
                        ? java.nio.file.Path.of(Device.dataDir(), "system", "activity-usage.bin")
                        : null);
        if (persistentAccounts) atm.setUsageStats(usageStats);
        services.put(Context.USAGE_STATS_SERVICE, StandIn.of(
                android.app.usage.IUsageStatsManager.class, usageStats).asBinder());
        // StorageStatsManager: app and volume sizes for file managers and cleaners.
        services.put(Context.STORAGE_STATS_SERVICE, StandIn.of(
                android.app.usage.IStorageStatsManager.class,
                new StorageStatsService(pm, atm::authenticatedPackageCodeForPid)).asBinder());
        pm.deviceAdminPolicy().configure(atm::authenticatedPackageCodeForPid, persistentAccounts,
                intent -> am.sendBroadcastFor(null, intent, null));
        services.put(Context.DEVICE_POLICY_SERVICE, StandIn.ofStrictDefaults(
                android.app.admin.IDevicePolicyManager.class,
                pm.deviceAdminPolicy()).asBinder());
        // Telephony over the host's cellular modem, if Windows reported one at boot
        // (docs/telephony.md); without one, AOSP's no-phone answers.
        TelephonyService.Endpoints telephony = TelephonyService.create(pm, am,
                location::isLocationEnabled);
        services.put(Context.TELEPHONY_SERVICE, StandIn.of(
                com.android.internal.telephony.ITelephony.class, telephony.phone).asBinder());
        services.put("iphonesubinfo", StandIn.of(
                com.android.internal.telephony.IPhoneSubInfo.class, telephony.phoneSubInfo).asBinder());
        services.put("device_identifiers", StandIn.of(
                android.os.IDeviceIdentifiersPolicyService.class,
                new DeviceServices.DeviceIdentifiersPolicyService()).asBinder());
        services.put("isub", StandIn.of(
                com.android.internal.telephony.ISub.class, telephony.subscriptions).asBinder());
        // The binder service's name, which TelephonyRegistryManager looks up, not
        // Context.TELEPHONY_REGISTRY_SERVICE ("telephony_registry", the manager's): under
        // that name registerTelephonyCallback / listen threw NullPointerException (Waze).
        services.put("telephony.registry", StandIn.of(
                com.android.internal.telephony.ITelephonyRegistry.class, telephony.registry).asBinder());
        // credential: CredentialManager for passkeys (docs/passkeys.md, ADR 0093). The system
        // server is the one credential provider, over Windows' WebAuthn API (WindowsWebAuthn,
        // null without its natives). Without that API, and for other credential types, the
        // answers are AOSP's for a device without a provider.
        services.put(Context.CREDENTIAL_SERVICE, StandIn.of(
                android.credentials.ICredentialManager.class,
                new CredentialManagerService(new CredentialManagerHost(am, pm),
                        WindowsWebAuthn.create(), new AssetLinks.Https())).asBinder());
        // The device credential (ADR 0091): Windows Hello, where Gesher can confirm it.
        // trust, the window manager's isKeyguardSecure, auth, the confirm-credential
        // activity and FEATURE_SECURE_LOCK_SCREEN all read this one decision.
        DeviceCredential credential = DeviceCredential.system();
        StandIn<android.app.trust.ITrustManager> trust = StandIn.of(
                android.app.trust.ITrustManager.class, new DeviceServices.TrustService(credential,
                        (permission, pid, uid) -> am.checkPermission(permission, pid, uid)
                                == android.content.pm.PackageManager.PERMISSION_GRANTED));
        services.put(Context.TRUST_SERVICE, trust.asBinder());
        // auth: BiometricManager and BiometricPrompt. AOSP registers it on every device; no
        // biometric sensor, the device credential as trust reports it, confirmed by
        // Windows Hello. The activity manager answers ACTION_CONFIRM_DEVICE_CREDENTIAL
        // with the same confirmation.
        AuthService auth = new AuthService(
                new AuthServiceHost(am, atm, pm, trust.asInterface()), credential);
        services.put(Context.AUTH_SERVICE, StandIn.of(
                android.hardware.biometrics.IAuthService.class, auth).asBinder());
        atm.setAuthService(auth);
        services.put(Context.SHORTCUT_SERVICE, StandIn.of(
                android.content.pm.IShortcutService.class,
                new DeviceServices.ShortcutService(pm, am.callers())).asBinder());
        services.put("sensitive_content_protection_service", StandIn.of(
                android.view.ISensitiveContentProtectionManager.class,
                new DeviceServices.SensitiveContentProtectionService()).asBinder());
        services.put(Context.DOMAIN_VERIFICATION_SERVICE, StandIn.of(
                android.content.pm.verify.domain.IDomainVerificationManager.class,
                new DeviceServices.DomainVerificationService(pm)).asBinder());
        // Load App Links state and verify installed packages' domains in the background. A
        // standalone or fixture service set (transient package state) does not verify.
        if (persistentAccounts) pm.domainVerifications().start();
        // Activity.requestPermissions asks it each permission's request state; without it
        // getSystemService(PermissionManager.class) is null and the request throws
        // NullPointerException (WhatsApp's phone number screen).
        services.put("permissionmgr", StandIn.of(android.permission.IPermissionManager.class,
                pm.permissions()).asBinder());
        services.put(Context.CROSS_PROFILE_APPS_SERVICE, StandIn.of(
                android.content.pm.ICrossProfileApps.class, new CrossProfileApps()).asBinder());
        return created;
    }

    /**
     * Serves {@code services} in this process: a stand-in servicemanager that knows them
     * replaces {@code ServiceManager.sServiceManager} (without a binder driver
     * BinderInternal.getContextObject() has no servicemanager to return), and they are
     * put in ServiceManager's cache, as bindApplication does on a device.
     */
    public static void installInProcess(Map<String, IBinder> services)
            throws ReflectiveOperationException {
        Map<String, IBinder> all = new TreeMap<>(services);
        StandIn<IServiceManager> sm =
                StandIn.of(IServiceManager.class, new ServiceManagerStandIn(all));
        Field f = ServiceManager.class.getDeclaredField("sServiceManager");
        f.setAccessible(true);
        f.set(null, sm.asInterface());
        ServiceManager.initServiceCache(new TreeMap<>(all));
        // Devices (docs/devices.md): media.camera, in the app's process in every mode.
        CameraService.installInProcess();
        // Accessibility over UI Automation and Windows' proxy (web3 track, ADR 0058).
        com.gesher.app.accessibility.AccessibilityService.installInProcess();
        com.gesher.net.WindowsProxy.installInProcess();
    }

    /** servicemanager in a single process: the services above, and nothing else. */
    public static final class ServiceManagerStandIn extends IServiceManager.Default {
        private final Map<String, IBinder> mServices;
        private final Map<String, Map<IBinder, Registration>> mNotifications = new LinkedHashMap<>();

        private final class Registration implements IBinder.DeathRecipient {
            final String name;
            final android.os.IServiceCallback callback;
            final IBinder token;
            private IBinder pending;
            private boolean dispatching;

            Registration(String name, android.os.IServiceCallback callback) {
                this.name = name;
                this.callback = callback;
                token = java.util.Objects.requireNonNull(callback.asBinder(), "callback binder");
            }

            @Override public void binderDied() { remove(this); }

            void notifyService(IBinder service) {
                synchronized (ServiceManagerStandIn.this) {
                    Map<IBinder, Registration> registrations = mNotifications.get(name);
                    if (registrations == null || registrations.get(token) != this
                            || mServices.get(name) != service) return;
                    synchronized (this) {
                        // Validate and enqueue atomically with service publication, so
                        // a delayed old snapshot cannot overwrite a pending replacement.
                        pending = service;
                        if (dispatching) return;
                        dispatching = true;
                    }
                }
                boolean completed = false;
                try {
                    while (true) {
                        synchronized (this) {
                            service = pending;
                            pending = null;
                            if (service == null) {
                                dispatching = false;
                                completed = true;
                                return;
                            }
                        }
                        synchronized (ServiceManagerStandIn.this) {
                            Map<IBinder, Registration> registrations = mNotifications.get(name);
                            if (registrations == null || registrations.get(token) != this
                                    || mServices.get(name) != service) continue;
                        }
                        // Never hold either monitor while calling a local observer. It
                        // may register a service watched by another active observer.
                        try {
                            callback.onRegistration(name, service);
                        } catch (android.os.RemoteException | RuntimeException e) {
                            remove(this);
                        }
                    }
                } finally {
                    if (!completed) {
                        synchronized (this) {
                            pending = null;
                            dispatching = false;
                        }
                    }
                }
            }
        }

        private synchronized void remove(Registration registration) {
            Map<IBinder, Registration> registrations = mNotifications.get(registration.name);
            if (registrations == null || registrations.get(registration.token) != registration) return;
            registrations.remove(registration.token);
            if (registrations.isEmpty()) mNotifications.remove(registration.name);
            registration.token.unlinkToDeath(registration, 0);
        }

        ServiceManagerStandIn(Map<String, IBinder> services) {
            mServices = new TreeMap<>(services);
        }

        @Override
        public synchronized IBinder getService(String name) {
            return mServices.get(name);
        }

        @Override
        public IBinder checkService(String name) {
            return getService(name);
        }

        @Override
        public Service getService2(String name) {
            ServiceWithMetadata s = new ServiceWithMetadata();
            s.service = getService(name);
            return Service.serviceWithMetadata(s);
        }

        @Override
        public Service checkService2(String name) {
            return getService2(name);
        }

        @Override
        public void addService(String name, IBinder service, boolean allowIsolated,
                int dumpPriority) {
            java.util.Objects.requireNonNull(name, "name");
            java.util.Objects.requireNonNull(service, "service");
            java.util.List<Registration> notify;
            synchronized (this) {
                mServices.put(name, service);
                Map<IBinder, Registration> registrations = mNotifications.get(name);
                notify = registrations == null ? java.util.Collections.emptyList()
                        : new java.util.ArrayList<>(registrations.values());
            }
            for (Registration registration : notify) registration.notifyService(service);
        }

        @Override
        public synchronized String[] listServices(int dumpPriority) {
            return mServices.keySet().toArray(new String[0]);
        }

        @Override
        public void registerForNotifications(String name, android.os.IServiceCallback callback)
                throws android.os.RemoteException {
            java.util.Objects.requireNonNull(name, "name");
            java.util.Objects.requireNonNull(callback, "callback");
            Registration registration = new Registration(name, callback);
            IBinder existing;
            synchronized (this) {
                Map<IBinder, Registration> registrations = mNotifications.get(name);
                if (registrations != null && registrations.containsKey(registration.token)) return;
                registration.token.linkToDeath(registration, 0);
                mNotifications.computeIfAbsent(name, unused -> new LinkedHashMap<>())
                        .put(registration.token, registration);
                existing = mServices.get(name);
            }
            // No callback runs under the registry lock. Reentrant unregister is safe.
            if (existing != null) registration.notifyService(existing);
        }

        @Override
        public void unregisterForNotifications(String name, android.os.IServiceCallback callback) {
            java.util.Objects.requireNonNull(callback, "callback");
            Registration registration;
            synchronized (this) {
                Map<IBinder, Registration> registrations = mNotifications.get(name);
                registration = registrations == null ? null : registrations.get(callback.asBinder());
            }
            if (registration != null) remove(registration);
        }

        @Override public String[] getDeclaredInstances(String iface) { return new String[0]; }
        @Override public String[] getUpdatableNames(String apex) { return new String[0]; }

        @Override
        public boolean isDeclared(String name) {
            return false;
        }
    }

    /** display: DisplayManagerService, with one display. */
    public static final class DisplayManager extends IDisplayManager.Default {
        @Override
        public android.hardware.display.WifiDisplayStatus getWifiDisplayStatus() {
            return new android.hardware.display.WifiDisplayStatus();
        }

        @Override
        public DisplayInfo getDisplayInfo(int displayId) {
            return displayId == Display.DEFAULT_DISPLAY
                    ? com.gesher.app.window.ApplicationDisplay.info() : null;
        }

        @Override
        public int[] getDisplayIds(boolean includeDisabled) {
            return new int[] {Display.DEFAULT_DISPLAY};
        }

        @Override
        public void registerCallback(IDisplayManagerCallback callback) {
            com.gesher.app.window.ApplicationDisplay.register(callback, -1L);
        }

        @Override
        public void registerCallbackWithEventMask(IDisplayManagerCallback callback,
                long eventsMask) {
            com.gesher.app.window.ApplicationDisplay.register(callback, eventsMask);
        }

        @Override
        public OverlayProperties getOverlaySupport() {
            // DisplayManagerService answers the composer's; the display has none of its
            // own (the natives are stand-ins until the graphics track's).
            return OverlayProperties.getDefault();
        }

        @Override
        public int getPreferredWideGamutColorSpaceId() {
            return 0;  // ColorSpace.Named.SRGB's id: the display has no wide color gamut
        }

        @Override
        public Point getStableDisplaySize() {
            return new Point(DeviceProfile.WIDTH, DeviceProfile.HEIGHT);
        }
    }

    /** mount: private app data and one emulated shared volume for the desktop user. */
    public static final class StorageService extends IStorageManager.Default {
        private static final long DEFAULT_LOW_STORAGE_MAX_BYTES = 500L * 1024 * 1024;
        private static final long DEFAULT_FULL_STORAGE_BYTES = 1024L * 1024;
        private final java.io.File mDataDirectory;

        public StorageService() {
            this(android.os.Environment.getDataDirectory());
        }

        private StorageService(java.io.File dataDirectory) {
            mDataDirectory = java.util.Objects.requireNonNull(dataDirectory);
        }

        private java.io.File mediaRoot() {
            return new java.io.File(mDataDirectory, "media");
        }

        private java.io.File sharedDirectory() {
            java.io.File path = new java.io.File(mediaRoot(), "0");
            // Creating the emulated view must not recreate a missing data volume.
            // Failed creation is represented as unmounted by directoryState below.
            if (mDataDirectory.isDirectory() && !path.isDirectory()) path.mkdirs();
            return path;
        }

        private static int directoryState(java.io.File path) {
            if (!path.isDirectory() || !path.canRead()) return VolumeInfo.STATE_UNMOUNTED;
            return path.canWrite() ? VolumeInfo.STATE_MOUNTED : VolumeInfo.STATE_MOUNTED_READ_ONLY;
        }

        private static java.io.File canonicalFile(java.io.File path) {
            try {
                return path.getCanonicalFile();
            } catch (java.io.IOException e) {
                return path.getAbsoluteFile();
            }
        }

        @Override
        public DiskInfo[] getDisks() {
            // There are no Android-managed physical/adoptable disks. The framework
            // unconditionally wraps this array with Arrays.asList().
            return new DiskInfo[0];
        }

        /**
         * StorageManager's volume events: the one data volume is never mounted, ejected or
         * moved while the device runs, so a listener has nothing to hear.
         */
        @Override
        public void registerListener(android.os.storage.IStorageEventListener listener) {
        }

        @Override
        public void unregisterListener(android.os.storage.IStorageEventListener listener) {
        }

        @Override
        public VolumeInfo[] getVolumes(int flags) {
            // The two views refer to the same backing storage. Android also includes
            // a private internal volume even though it has no DiskInfo or fsUuid.
            // StorageManager.getUuidForPath compares File.getCanonicalPath() against
            // VolumeInfo.path, so canonicalize non-canonical ANDROID_DATA paths
            // (such as Windows 8.3 short paths for non-ASCII profile directories).
            VolumeInfo internal = new VolumeInfo(VolumeInfo.ID_PRIVATE_INTERNAL,
                    VolumeInfo.TYPE_PRIVATE, null, null);
            internal.state = directoryState(mDataDirectory);
            internal.path = canonicalFile(mDataDirectory).getPath();

            VolumeInfo shared = new VolumeInfo(VolumeInfo.ID_EMULATED_INTERNAL + ";0",
                    VolumeInfo.TYPE_EMULATED, null, null);
            shared.mountUserId = 0;
            shared.mountFlags = VolumeInfo.MOUNT_FLAG_PRIMARY
                    | VolumeInfo.MOUNT_FLAG_VISIBLE_FOR_READ | VolumeInfo.MOUNT_FLAG_VISIBLE_FOR_WRITE;
            shared.state = directoryState(sharedDirectory());
            // VolumeInfo appends the user ID in getPathForUser(); StorageVolume
            // below contains that final per-user path instead.
            shared.path = canonicalFile(mediaRoot()).getPath();
            shared.internalPath = shared.path;
            PcStorageSettings pc = PcStorageSettings.load(mDataDirectory);
            if (!pc.enabled()) {
                return new VolumeInfo[] {internal, shared};
            }
            java.util.List<VolumeInfo> volumes = new java.util.ArrayList<>();
            volumes.add(internal);
            volumes.add(shared);
            java.io.File userProfileDir = PcStorageSettings.userProfileDir();
            if (userProfileDir != null && userProfileDir.isDirectory()) {
                volumes.add(pcVolumeInfo("public:pc_user", "PC-USER", userProfileDir));
            }
            for (char drive : pc.drives()) {
                java.io.File driveRoot = PcStorageSettings.driveRoot(drive);
                if (driveRoot.isDirectory()) {
                    volumes.add(pcVolumeInfo("public:pc_" + drive, "PC-" + drive, driveRoot));
                }
            }
            return volumes.toArray(new VolumeInfo[0]);
        }

        private static VolumeInfo pcVolumeInfo(String id, String fsUuid, java.io.File backingDir) {
            VolumeInfo volume = new VolumeInfo(id, VolumeInfo.TYPE_PUBLIC, null, null);
            volume.fsUuid = fsUuid;
            volume.mountUserId = 0;
            volume.mountFlags = VolumeInfo.MOUNT_FLAG_VISIBLE_FOR_READ
                    | VolumeInfo.MOUNT_FLAG_VISIBLE_FOR_WRITE;
            volume.path = "/storage/" + fsUuid;
            volume.internalPath = volume.path;
            volume.state = directoryState(backingDir);
            return volume;
        }

        @Override
        public VolumeRecord[] getVolumeRecords(int flags) {
            // No previously adopted/removable volumes are remembered by this runtime.
            return new VolumeRecord[0];
        }

        @Override
        public boolean isCeStorageUnlocked(int userId) {
            // The host session already exposes this user's data; no separate Android
            // key unlock is needed. StrictMode consults this independently of IUserManager.
            return userId == 0;
        }

        private static android.os.ParcelableException storageFailure(String message) {
            return new android.os.ParcelableException(new java.io.IOException(message));
        }

        private java.io.File allocationPath(String volumeUuid) {
            if (!java.util.Objects.equals(StorageManager.UUID_PRIVATE_INTERNAL, volumeUuid)) {
                throw storageFailure("Unknown storage volume " + volumeUuid);
            }
            java.io.File path = mDataDirectory;
            if (directoryState(path) != VolumeInfo.STATE_MOUNTED) {
                throw storageFailure("Internal storage is unavailable or read-only");
            }
            return path;
        }

        private static void checkAllocationFlags(int flags, String callingPackage) {
            if ((flags & StorageManager.FLAG_ALLOCATE_AGGRESSIVE) == 0) return;
            Created created = sLast;
            if (created == null) {
                throw new SecurityException("Aggressive allocation requires ALLOCATE_AGGRESSIVE");
            }
            CallerIdentity caller = created.am.callers();
            caller.requirePackage(callingPackage);
            if (!caller.isSystem() && created.pm.permissions().checkPermission(callingPackage,
                    android.Manifest.permission.ALLOCATE_AGGRESSIVE)
                    != android.content.pm.PackageManager.PERMISSION_GRANTED) {
                throw new SecurityException("Aggressive allocation requires ALLOCATE_AGGRESSIVE");
            }
        }

        private static long reservedBytes(java.io.File path, int flags) {
            if ((flags & StorageManager.FLAG_ALLOCATE_AGGRESSIVE) != 0) {
                return Math.max(0, SettingsProvider.globalLong(
                        android.provider.Settings.Global.SYS_STORAGE_FULL_THRESHOLD_BYTES,
                        DEFAULT_FULL_STORAGE_BYTES));
            }
            long percent = Math.max(0, Math.min(100, SettingsProvider.globalLong(
                    android.provider.Settings.Global.SYS_STORAGE_THRESHOLD_PERCENTAGE,
                    StorageManager.DEFAULT_STORAGE_THRESHOLD_PERCENT_LOW)));
            long total = path.getTotalSpace();
            // Avoid overflowing the multiplication on very large filesystems.
            long lowBytes = total / 100 * percent + total % 100 * percent / 100;
            long maxBytes = Math.max(0, SettingsProvider.globalLong(
                    android.provider.Settings.Global.SYS_STORAGE_THRESHOLD_MAX_BYTES,
                    DEFAULT_LOW_STORAGE_MAX_BYTES));
            return Math.min(lowBytes, maxBytes);
        }

        @Override
        public long getAllocatableBytes(String volumeUuid, int flags, String callingPackage) {
            checkAllocationFlags(flags, callingPackage);
            java.io.File path = allocationPath(volumeUuid);
            // No Android cache-reclamation/quota backend is present. Only actually
            // usable host space is offered, retaining Android's low-storage reserve.
            return allocatableBytes(path, flags);
        }

        static long allocatableBytes(java.io.File path, int flags) {
            if ((flags & StorageManager.FLAG_ALLOCATE_CACHE_ONLY) != 0) return 0;
            return Math.max(0, path.getUsableSpace() - reservedBytes(path, flags));
        }

        @Override
        public void allocateBytes(String volumeUuid, long bytes, int flags, String callingPackage) {
            if (bytes < 0) throw new IllegalArgumentException("Allocation size must not be negative");
            long available = getAllocatableBytes(volumeUuid,
                    (flags & ~StorageManager.FLAG_ALLOCATE_CACHE_ONLY)
                            | StorageManager.FLAG_ALLOCATE_NON_CACHE_ONLY, callingPackage);
            if (bytes > available) {
                throw storageFailure("Failed to allocate " + bytes + " because only "
                        + available + " bytes are allocatable");
            }
            // This overload ensures capacity; it does not allocate a particular file
            // or reserve bytes against other writers (the same distinction as Android).
            // The framework's FileDescriptor overload performs the file operation
            // through the native layer.
        }

        @Override
        public StorageVolume[] getVolumeList(int userId, String callingPackage, int flags) {
            if (userId != 0) return new StorageVolume[0];
            java.io.File path = canonicalFile(sharedDirectory());
            StorageVolume primary = new StorageVolume("emulated;" + userId, path, path,
                    "Internal shared storage", true /* primary */, false /* removable */,
                    true /* emulated */, false /* externallyManaged */,
                    false /* allowMassStorage */, 0 /* maxFileSize: no limit */,
                    android.os.UserHandle.of(userId), StorageManager.UUID_DEFAULT, null /* fsUuid */,
                    VolumeInfo.getEnvironmentForState(directoryState(path)));
            PcStorageSettings pc = PcStorageSettings.load(mDataDirectory);
            if (!pc.enabled()) {
                return new StorageVolume[] {primary};
            }
            java.util.List<StorageVolume> volumes = new java.util.ArrayList<>();
            volumes.add(primary);
            java.io.File userProfileDir = PcStorageSettings.userProfileDir();
            if (userProfileDir != null && userProfileDir.isDirectory()) {
                volumes.add(pcStorageVolume(userId, "public:pc_user", "PC-USER",
                        "PC User Files", userProfileDir));
            }
            for (char drive : pc.drives()) {
                java.io.File driveRoot = PcStorageSettings.driveRoot(drive);
                if (driveRoot.isDirectory()) {
                    volumes.add(pcStorageVolume(userId, "public:pc_" + drive, "PC-" + drive,
                            "PC Drive (" + drive + ":)", driveRoot));
                }
            }
            return volumes.toArray(new StorageVolume[0]);
        }

        private static StorageVolume pcStorageVolume(int userId, String id, String fsUuid,
                String description, java.io.File backingDir) {
            java.io.File guestPath = new java.io.File("/storage/" + fsUuid);
            return new StorageVolume(id, guestPath, guestPath, description,
                    false /* primary */, true /* removable */, false /* emulated */,
                    false /* externallyManaged */, false /* allowMassStorage */,
                    0 /* maxFileSize: no limit */, android.os.UserHandle.of(userId),
                    null /* uuid */, fsUuid,
                    VolumeInfo.getEnvironmentForState(directoryState(backingDir)));
        }

        @Override
        public void mkdirs(String callingPkg, String path) {
            Created created = sLast;
            ApkPackage owner = null;
            if (created != null) {
                CallerIdentity callers = created.am.callers();
                if (!callers.isSystem()) {
                    owner = callers.requireCurrentPackage(callingPkg);
                }
            } else if (!android.os.UserHandle.isCore(android.os.Binder.getCallingUid())) {
                throw new SecurityException("Cannot verify storage caller");
            }
            java.io.File target = ExternalStorageAccess.resolveMkdirsPath(
                    created == null ? null : created.pm, owner, path);
            if (!target.isDirectory()) {
                target.mkdirs();
                if (!target.isDirectory()) {
                    throw new IllegalStateException("Failed to prepare " + target);
                }
            }
        }
    }

    /** A single-user Windows runtime has no work profile to request access to. */
    public static final class CrossProfileApps extends android.content.pm.ICrossProfileApps.Default {
        @Override public java.util.List<android.os.UserHandle> getTargetUserProfiles(String pkg) {
            return java.util.Collections.emptyList();
        }
        @Override public boolean canInteractAcrossProfiles(String pkg) { return false; }
        @Override public boolean canRequestInteractAcrossProfiles(String pkg) { return false; }
        @Override public boolean canConfigureInteractAcrossProfiles(int userId, String pkg) { return false; }
        @Override public boolean canUserAttemptToConfigureInteractAcrossProfiles(int userId, String pkg) { return false; }
        @Override public void startActivityAsUser(android.app.IApplicationThread caller,
                String pkg, String attributionTag, android.content.ComponentName component,
                int userId, boolean launchMainActivity, android.os.IBinder token, android.os.Bundle options) {
            throw new SecurityException("No cross-profile target exists on this device");
        }
        @Override public void startActivityAsUserByIntent(android.app.IApplicationThread caller,
                String pkg, String attributionTag, android.content.Intent intent, int userId,
                android.os.IBinder token, android.os.Bundle options) {
            throw new SecurityException("No cross-profile target exists on this device");
        }
        @Override public void setInteractAcrossProfilesAppOp(int userId, String pkg, int mode) {
            throw new SecurityException("Cross-profile access is unavailable");
        }
        @Override public void resetInteractAcrossProfilesAppOps(int userId, java.util.List<String> pkgs) {
            throw new SecurityException("Cross-profile access is unavailable");
        }
        @Override public void clearInteractAcrossProfilesAppOps(int userId) {
            throw new SecurityException("Cross-profile access is unavailable");
        }
    }

    /** user: UserManagerService, with the system user, running and unlocked. */
    public static final class UserManager extends IUserManager.Default {
        static UserInfo owner() {
            return new UserInfo(0, "Owner", null,
                    UserInfo.FLAG_ADMIN | UserInfo.FLAG_FULL | UserInfo.FLAG_SYSTEM,
                    android.os.UserManager.USER_TYPE_FULL_SYSTEM);
        }

        @Override
        public int[] getProfileIds(int userId, boolean enabledOnly) {
            // The only user is enabled and has no additional profiles. Android's
            // UserManager wrappers require the queried user itself in this array.
            return userId == 0 ? new int[] {0} : new int[0];
        }

        @Override
        public java.util.List<UserInfo> getProfiles(int userId, boolean enabledOnly) {
            return userId == 0 ? java.util.Collections.singletonList(owner())
                    : java.util.Collections.emptyList();
        }

        @Override
        public java.util.List<UserInfo> getUsers(boolean excludeDying) {
            return java.util.Collections.singletonList(owner());
        }

        @Override
        public int getUserSerialNumber(int userId) {
            return userId == 0 ? 0 : -1;
        }

        @Override
        public int getUserHandle(int userSerialNumber) {
            return userSerialNumber == 0 ? 0 : -1;
        }

        @Override
        public String getUserName() {
            return owner().name;
        }

        @Override
        public android.os.Bundle getUserRestrictions(int userId) {
            // The public manager returns this directly; callers read Bundle keys.
            // An unmanaged user has no restrictions, represented by a fresh Bundle.
            return new android.os.Bundle();
        }

        @Override
        public android.os.Bundle getApplicationRestrictions(String packageName) {
            // This desktop user has no Android application restrictions. The
            // framework contract represents that absence with an empty Bundle.
            return new android.os.Bundle();
        }

        @Override
        public android.os.Bundle getApplicationRestrictionsForUser(String packageName, int userId) {
            return new android.os.Bundle();
        }

        @Override
        public UserInfo getUserInfo(int userId) {
            return userId == 0 ? owner() : null;
        }

        @Override
        public boolean isUserUnlocked(int userId) {
            return userId == 0;
        }

        @Override
        public boolean isUserUnlockingOrUnlocked(int userId) {
            return userId == 0;
        }

        @Override
        public boolean isUserRunning(int userId) {
            return userId == 0;
        }

        /** As UserManagerService: "" for a user that is not a profile, null for no user. */
        @Override
        public String getProfileType(int userId) {
            return userId == 0 ? "" : null;
        }

        @Override
        public boolean isDemoUser(int userId) {
            return false;
        }
    }
}
