; Gesher's Windows installer (Inno Setup 6), built in CI by the package job:
;   iscc /DBuildDir=<dir with the build output> /DAppVersion=<x.y.z | x.y.z.n> gesher.iss
; Installs per user (no administrator rights) into
; %LOCALAPPDATA%\Programs\Gesher, puts `gesher` and `gesher-app` on the user's
; PATH, adds Start menu entries and opens `.apk`
; files with gesher-app (docs/installer.md). Apps installed with gesher-app get
; Start menu shortcuts in {userprograms}\Gesher Apps (com.gesher.app.shell),
; which the uninstaller removes.

#ifndef BuildDir
  #error Pass /DBuildDir=<build output directory>
#endif
#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
; The microG release Setup downloads (the URLs in NextButtonClick and
; gesher-app-microg.ps1 -AutoDownload; keep them together). gesher-app-microg.ps1
; records it in MicrogVersionFile, so a later update offers the newer release.
#define MicrogRelease "v0.3.17.252432"

[Setup]
AppId={{6A1F3C2E-5B7D-4E8A-9C0F-1D2E3F4A5B6C}
AppName=Gesher
AppVersion={#AppVersion}
VersionInfoVersion={#AppVersion}
VersionInfoProductVersion={#AppVersion}
VersionInfoProductTextVersion={#AppVersion}
AppPublisher=Gesher
DefaultDirName={localappdata}\Programs\Gesher
DisableDirPage=no
DefaultGroupName=Gesher
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
; Portable extraction must never create or remove a normal installation's uninstall registration.
Uninstallable=not IsPortableInstall
CreateUninstallRegKey=not IsPortableInstall
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
ChangesEnvironment=yes
ChangesAssociations=yes
OutputBaseFilename=gesher-setup-{#AppVersion}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
UninstallDisplayName=Gesher {#AppVersion}
; Gesher's icon (tools/icons/make-icons.py): Setup, Add/Remove Programs, the
; Start menu entries and the .apk file type.
SetupIconFile=gesher.ico
UninstallDisplayIcon={app}\gesher.ico
; Setup closes (Restart Manager) what uses a file it replaces, but not for the
; .apk icon handler: Explorer keeps gesher_shellext.dll loaded, and so does any
; program whose file dialog showed an APK. Closing them took the desktop away
; (Explorer) mid-update. PrepareToInstall moves the loaded copy aside instead.
CloseApplicationsFilter=*.exe,*.chm
LanguageDetectionMethod=uilanguage
ShowLanguageDialog=no
UsePreviousLanguage=no

[Languages]
; InfoBeforeFile: the security notice (docs/sandbox.md), shown before installing.
Name: "en"; MessagesFile: "compiler:Default.isl"; InfoBeforeFile: "security-notice.txt"
Name: "he"; MessagesFile: "compiler:Languages\Hebrew.isl"; InfoBeforeFile: "security-notice.he.txt"

#include "ui-messages.iss"

[Files]
; Every installed app uses the protected machine runtime. The separate elevated
; installer verifies the adjacent payload against its compiled file hashes and
; retains its Program Files ACL and stable service profile.
Source: "{#BuildDir}\protected-runtime-setup.exe"; Flags: dontcopy
Source: "gesher-standalone-retirement.ps1"; Flags: dontcopy
Source: "{#BuildDir}\protected-runtime-setup.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\dalvikvm.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\gesher-media-host.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\gesher-filesystem-host.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\libgesher_account_crypto.so"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\libgesher_install_pipe.so"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\libgesher_webview_bridge.so"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\webview-auth-extension\manifest.json"; DestDir: "{app}\webview-auth-extension"; Flags: ignoreversion
Source: "{#BuildDir}\webview-auth-extension\worker.js"; DestDir: "{app}\webview-auth-extension"; Flags: ignoreversion
; Earlier runtimes marked these packaged code files read-only. Replace them
; on upgrade without offering to keep incompatible versions of individual JARs.
Source: "{#BuildDir}\core-oj.jar"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "{#BuildDir}\core-libart.jar"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "{#BuildDir}\core-icu4j.jar"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "{#BuildDir}\icudt*l.dat"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\hello.dex"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "{#BuildDir}\framework.jar"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "{#BuildDir}\framework-res.apk"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "{#BuildDir}\build.prop"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\gesher-app.jar"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
; The org.apache.http.legacy shared library (not on the boot class path), and
; its declaration: gesher-app.ps1 installs both under $ANDROID_ROOT.
Source: "{#BuildDir}\org.apache.http.legacy.jar"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "etc\permissions\org.apache.http.legacy.xml"; DestDir: "{app}\etc\permissions"; Flags: ignoreversion
Source: "{#BuildDir}\com.android.location.provider.jar"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "etc\permissions\com.android.location.provider.xml"; DestDir: "{app}\etc\permissions"; Flags: ignoreversion
; Android's android.test.base, android.test.mock and android.test.runner shared
; libraries (frameworks/base/test-*; JUnit 3 under the CPL, JUNIT-CPL-NOTICES.txt),
; with their declarations: gesher-app.ps1 installs them under $ANDROID_ROOT.
Source: "{#BuildDir}\android.test.base.jar"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "etc\permissions\android.test.base.xml"; DestDir: "{app}\etc\permissions"; Flags: ignoreversion
Source: "{#BuildDir}\android.test.mock.jar"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "etc\permissions\android.test.mock.xml"; DestDir: "{app}\etc\permissions"; Flags: ignoreversion
Source: "{#BuildDir}\android.test.runner.jar"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
Source: "etc\permissions\android.test.runner.xml"; DestDir: "{app}\etc\permissions"; Flags: ignoreversion
Source: "licenses\JUNIT-CPL-NOTICES.txt"; DestDir: "{app}\licenses"; Flags: ignoreversion
Source: "etc\permissions\privapp-permissions-microg.xml"; DestDir: "{app}\etc\permissions"; Flags: ignoreversion
Source: "{#BuildDir}\binderd.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\gesher-drop-worker.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\servicemanager.exe"; DestDir: "{app}"; Flags: ignoreversion
; gesher-exec (docs/exec.md): runs an app's ELF executables (ProcessBuilder) next to dalvikvm.
Source: "{#BuildDir}\gesher-exec.exe"; DestDir: "{app}"; Flags: ignoreversion
; gesher-launch (compat/shell/gesher_launch.cc): what the apps' shortcuts, a
; double-clicked .apk and a toast click start: gesher-app with no console window.
Source: "{#BuildDir}\gesher-launch.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\gesher-app.exe"; DestDir: "{app}"; Flags: ignoreversion
; The .apk file type's icon handler (compat/shell/gesher_shellext.cc): an APK
; shows its app's icon in Explorer, which keeps it loaded: an update renames the
; loaded copy (PrepareToInstall) and writes the new one beside it.
Source: "{#BuildDir}\gesher_shellext.dll"; DestDir: "{app}"; Flags: ignoreversion
; dex2oat and profman (docs/compiled-code.md, ADR 0054): the device compiles apps at
; install and, with their JIT profiles, in the background.
Source: "{#BuildDir}\dex2oat.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\profman.exe"; DestDir: "{app}"; Flags: ignoreversion
; oatdump independently inspects this runtime's oat/vdex/app images (ADR 0065).
Source: "{#BuildDir}\oatdump.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\lifecycle.apk"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
; Gesher Camera (ADR 0051): ACTION_IMAGE_CAPTURE's app, installed by the Gesher device when the PC has a camera.
Source: "{#BuildDir}\gesher-camera.apk"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
; Gesher Text-to-speech (docs/tts.md): the TextToSpeechService engine, installed by the Gesher device when Windows has voices.
Source: "{#BuildDir}\gesher-tts.apk"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
; Gesher Speech Recognition (docs/speech-recognition.md): the RecognitionService, installed by the Gesher device when Windows has speech recognizers.
Source: "{#BuildDir}\gesher-stt.apk"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
; Gesher Widgets (docs/app-widgets.md): the device's App Widget host, installed by the Gesher device at every start.
Source: "{#BuildDir}\gesher-widgets.apk"; DestDir: "{app}"; Flags: ignoreversion overwritereadonly
; The boot image (docs/boot-image.md): the boot class path's classes, verified
; and linked by dex2oat, which dalvikvm maps instead of loading them one by one.
Source: "{#BuildDir}\framework\x86_64\*"; DestDir: "{app}\framework\x86_64"; Flags: ignoreversion
; ANGLE (docs/angle.md): OpenGL ES and EGL over Direct3D 11, BSD-licensed;
; its license and those of the code linked into it are in ANGLE-NOTICES.txt.
Source: "{#BuildDir}\libEGL.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\libGLESv2.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\ANGLE-NOTICES.txt"; DestDir: "{app}\licenses"; Flags: ignoreversion
; The arm64 translator (docs/arm64.md, ADR 0047): dalvikvm LoadLibrary()s it to
; run arm64-v8a apps' native code. dynarmic is 0BSD (DYNARMIC-NOTICES.txt).
Source: "{#BuildDir}\gesher_arm64.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\DYNARMIC-NOTICES.txt"; DestDir: "{app}\licenses"; Flags: ignoreversion
; The system fonts and fonts.xml (docs/fonts.md): Roboto and DroidSansMono
; (Apache 2.0), Noto Sans Hebrew and Noto Serif (OFL 1.1); gesher-app.ps1
; installs them as $ANDROID_ROOT/fonts and $ANDROID_ROOT/etc/fonts.xml.
Source: "{#BuildDir}\fonts\*"; DestDir: "{app}\fonts"; Flags: ignoreversion
Source: "{#BuildDir}\FONTS-NOTICES.txt"; DestDir: "{app}\licenses"; Flags: ignoreversion
; Time zone data (docs/posix.md): the com.android.tzdata module's files,
; $ANDROID_TZDATA_ROOT for both launchers.
Source: "{#BuildDir}\tzdata\*"; DestDir: "{app}\tzdata"; Flags: ignoreversion recursesubdirs
Source: "{#BuildDir}\TZDATA-NOTICES.txt"; DestDir: "{app}\licenses"; Flags: ignoreversion
; Networking (docs/network.md): Android's CA certificates, which dalvikvm joins
; with the roots Windows trusts as the system CAs ($ANDROID_ROOT/etc/security/cacerts),
; and the licenses of BoringSSL, Conscrypt, OkHttp, Brotli and BouncyCastle.
Source: "{#BuildDir}\cacerts\*"; DestDir: "{app}\cacerts"; Flags: ignoreversion
Source: "{#BuildDir}\NET-NOTICES.txt"; DestDir: "{app}\licenses"; Flags: ignoreversion
; Gesher's default ringtone, notification and alarm sounds (docs/media.md):
; gesher-app.ps1 installs them as $ANDROID_ROOT/media/audio.
Source: "{#BuildDir}\media\audio\*"; DestDir: "{app}\media\audio"; Flags: ignoreversion recursesubdirs
Source: "gesher.cmd"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-app.cmd"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-app.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-app-microg.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-control-panel.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-private-desktop.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-logs.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-preferences.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-proxy.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-runtime.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-metadata.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-apps.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-refresh.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-access.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-requests.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-dialogs.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-updates.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-camera.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-storage.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-accounts.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-background-actions.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-install.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-app-actions.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-support.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-navigation.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-status.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-recents.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-device-settings.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-nfc.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-diagnostics.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-diagnostics-filter.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-app-context-menu.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-repair-protected-permissions.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-actions.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-view.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-theme.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-dashboard.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-home.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-settings.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-device.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-apps.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-allapps.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-notifications.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-battery.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-storage.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-bluetooth.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-google.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-store.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-camera.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-updates.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-about.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-page-recents.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-appinfo.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-confirm.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-message.xaml"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-panel-native.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-android-host.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-android-appdata.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-android-appinfo.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-update.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-runtime-files.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "gesher-ui.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "ui-messages.json"; DestDir: "{app}"; Flags: ignoreversion
Source: "licenses\APKSIG-LICENSE.txt"; DestDir: "{app}\licenses"; Flags: ignoreversion
Source: "licenses\BIONIC-GDTOA-NOTICES.txt"; DestDir: "{app}\licenses"; Flags: ignoreversion
Source: "licenses\ICU-CALENDAR-LICENSE.txt"; DestDir: "{app}\licenses"; Flags: ignoreversion
; Reached from the Start menu entry; the finish page offers no "show README".
Source: "README.txt"; DestDir: "{app}"; Flags: ignoreversion; Languages: en
Source: "README.he.txt"; DestDir: "{app}"; DestName: "README.txt"; Flags: ignoreversion; Languages: he
Source: "gesher.ico"; DestDir: "{app}"; Flags: ignoreversion

[INI]
; The updater reads this installation's version, not a CI artifact name or a
; registry entry that could describe a different checkout.
Filename: "{app}\gesher-version.ini"; Section: "Gesher"; Key: "Version"; String: "{#AppVersion}"; Flags: uninsdeleteentry uninsdeletesectionifempty

[Tasks]
; android.webkit.WebView runs on Microsoft Edge WebView2 (docs/webview.md):
; Windows 11 has its runtime; elsewhere Setup offers to install it (Microsoft's
; Evergreen bootstrapper, downloaded; a per-user install without elevation).
Name: "webview2"; Description: "{cm:setup_webview}"; Check: not WebView2Installed
; microG: offered unchecked when this profile has none; when it has microG staged
; (gesher-app-microg.ps1) from another release, or from an unrecorded one, Setup
; offers the update instead, checked; when it already has this release, neither.
Name: "microg"; Description: "{cm:setup_microg}"; Flags: unchecked; Check: not MicrogInstalled
Name: "microgupdate"; Description: "{cm:setup_microg_update}"; Check: MicrogOutdated
Name: "aurora"; Description: "{cm:setup_aurora}"; Flags: unchecked

[Icons]
Name: "{autoprograms}\{cm:setup_control_panel}"; Filename: "{app}\gesher-launch.exe"; Parameters: "control-panel"; WorkingDir: "{app}"; IconFilename: "{app}\gesher.ico"; Check: not IsPortableInstall
Name: "{autoprograms}\{cm:setup_readme}"; Filename: "{app}\README.txt"; Check: not IsPortableInstall

[InstallDelete]
Type: files; Name: "{autoprograms}\Gesher Hello.lnk"; Check: not IsPortableInstall
Type: files; Name: "{autoprograms}\גשר — דוגמה.lnk"; Check: not IsPortableInstall

[Registry]
; The `.apk` association, per user (HKCU\Software\Classes). Gesher.Apk opens
; an APK with gesher-app. Gesher always joins `.apk`'s "Open with" list, but
; becomes the default only when no other ProgID owns `.apk` (ApkUnclaimed), and
; never touches Explorer's UserChoice. The uninstaller removes `.apk`'s default
; only while it still names Gesher.Apk (CurUninstallStepChanged).
Root: HKCU; Subkey: "Software\Classes\.apk"; ValueType: string; ValueName: ""; ValueData: "Gesher.Apk"; Check: (not IsPortableInstall) and ApkUnclaimed
Root: HKCU; Subkey: "Software\Classes\.apk\OpenWithProgids"; ValueType: string; ValueName: "Gesher.Apk"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\Gesher.Apk"; ValueType: string; ValueName: ""; ValueData: "{cm:setup_apk}"; Flags: uninsdeletekey; Check: not IsPortableInstall
; The APKs Explorer opens go to the recent list of Gesher.Installer, not of every
; app whose shortcut runs gesher-launch.exe (each app's taskbar jump list).
Root: HKCU; Subkey: "Software\Classes\Gesher.Apk"; ValueType: string; ValueName: "AppUserModelID"; ValueData: "Gesher.Installer"; Check: not IsPortableInstall
; Each APK's icon comes from Gesher's icon handler (DefaultIcon %1): its app's
; for an APK Gesher installed, gesher.ico for any other.
Root: HKCU; Subkey: "Software\Classes\Gesher.Apk\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "%1"; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\Gesher.Apk\shellex\IconHandler"; ValueType: string; ValueName: ""; ValueData: "{{6B0C3C9E-2D1B-4E57-9B7A-3F2C8E4D1A50}"; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\CLSID\{{6B0C3C9E-2D1B-4E57-9B7A-3F2C8E4D1A50}"; ValueType: string; ValueName: ""; ValueData: "Gesher APK icon handler"; Flags: uninsdeletekey; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\CLSID\{{6B0C3C9E-2D1B-4E57-9B7A-3F2C8E4D1A50}\InprocServer32"; ValueType: string; ValueName: ""; ValueData: "{app}\gesher_shellext.dll"; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\CLSID\{{6B0C3C9E-2D1B-4E57-9B7A-3F2C8E4D1A50}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\Gesher.Apk\shell\open"; ValueType: string; ValueName: ""; ValueData: "{cm:setup_run}"; Check: not IsPortableInstall
; gesher-launch.exe: no console window flashes (compat/shell/gesher_launch.cc).
Root: HKCU; Subkey: "Software\Classes\Gesher.Apk\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\gesher-launch.exe"" ""%1"""; Check: not IsPortableInstall
; Split APK bundles use the same integration as `.apk`, including per-file
; icons drawn from the base APK and resource splits.
Root: HKCU; Subkey: "Software\Classes\.xapk"; ValueType: string; ValueName: ""; ValueData: "Gesher.Xapk"; Check: (not IsPortableInstall) and BundleUnclaimed('.xapk')
Root: HKCU; Subkey: "Software\Classes\.xapk\OpenWithProgids"; ValueType: string; ValueName: "Gesher.Xapk"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\.apks"; ValueType: string; ValueName: ""; ValueData: "Gesher.Xapk"; Check: (not IsPortableInstall) and BundleUnclaimed('.apks')
Root: HKCU; Subkey: "Software\Classes\.apks\OpenWithProgids"; ValueType: string; ValueName: "Gesher.Xapk"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\.apkm"; ValueType: string; ValueName: ""; ValueData: "Gesher.Xapk"; Check: (not IsPortableInstall) and BundleUnclaimed('.apkm')
Root: HKCU; Subkey: "Software\Classes\.apkm\OpenWithProgids"; ValueType: string; ValueName: "Gesher.Xapk"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\.apk+"; ValueType: string; ValueName: ""; ValueData: "Gesher.Xapk"; Check: (not IsPortableInstall) and BundleUnclaimed('.apk+')
Root: HKCU; Subkey: "Software\Classes\.apk+\OpenWithProgids"; ValueType: string; ValueName: "Gesher.Xapk"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\Gesher.Xapk"; ValueType: string; ValueName: ""; ValueData: "{cm:setup_bundle}"; Flags: uninsdeletekey; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\Gesher.Xapk"; ValueType: string; ValueName: "AppUserModelID"; ValueData: "Gesher.Installer"; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\Gesher.Xapk\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "%1"; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\Gesher.Xapk\shellex\IconHandler"; ValueType: string; ValueName: ""; ValueData: "{{6B0C3C9E-2D1B-4E57-9B7A-3F2C8E4D1A50}"; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\Gesher.Xapk\shell\open"; ValueType: string; ValueName: ""; ValueData: "{cm:setup_run}"; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\Gesher.Xapk\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\gesher-launch.exe"" ""%1"""; Check: not IsPortableInstall
; Gesher's toast activator (ADR 0051): the CustomActivator of every app's
; AppUserModelID. A click on an app's toast when no Gesher device runs makes COM
; start `gesher-app toast-activated`, which starts the device and hands it the
; click (the notification's intent is sent).
Root: HKCU; Subkey: "Software\Classes\CLSID\{{C18D9445-A7F0-472E-985F-AC354EBEB660}"; ValueType: string; ValueName: ""; ValueData: "Gesher toast activator"; Flags: uninsdeletekey; Check: not IsPortableInstall
Root: HKCU; Subkey: "Software\Classes\CLSID\{{C18D9445-A7F0-472E-985F-AC354EBEB660}\LocalServer32"; ValueType: string; ValueName: ""; ValueData: """{app}\gesher-launch.exe"" toast-activated"; Check: not IsPortableInstall

[UninstallRun]
; The Gesher device (binderd, servicemanager, the system server and app
; processes, docs/services.md) runs from {app} and keeps files of
; {localappdata}\Gesher open: it is stopped first.
Filename: "{cmd}"; Parameters: "/d /c """"{app}\gesher-app.cmd"" shutdown"""; Flags: runhidden waituntilterminated; RunOnceId: "GesherDeviceShutdown"

[UninstallDelete]
Type: files; Name: "{app}\gesher-version.ini"
; The runtime's directories (gesher.ps1), the installed packages and the logs.
Type: filesandordirs; Name: "{localappdata}\Gesher"
; The installed apps' Start menu shortcuts (gesher-app install; their icons are
; in the packages' data directories, above).
; Every translated Start menu folder is listed by ui-messages.iss.
Type: files; Name: "{autoprograms}\Gesher Hello.lnk"
Type: files; Name: "{autoprograms}\גשר — דוגמה.lnk"
; Icon handlers an update moved aside (PrepareToInstall) while Explorer had them loaded.
Type: files; Name: "{app}\gesher_shellext.*.old"

[Code]
const
  EnvKey = 'Environment';
  ApkKey = 'Software\Classes\.apk';
  ApkProgId = 'Gesher.Apk';
  BundleProgId = 'Gesher.Xapk';

var
  InstallTypePage: TInputOptionWizardPage;
  PortableFinalizeFailed: Boolean;

function IsPortableInstall(): Boolean;
var
  I: Integer;
begin
  for I := 1 to ParamCount do
  begin
    if CompareText(ParamStr(I), '/PORTABLE') = 0 then
    begin
      Result := True;
      Exit;
    end;
  end;
  if InstallTypePage <> nil then
    Result := (InstallTypePage.SelectedValueIndex = 1)
  else
    Result := False;
end;

// Fresh portable installs use a flat folder. Updating a portable ZIP keeps
// its runtime in App while the marker, data and public launcher stay above it.
function PortableRoot(): String;
var
  Dir, Parent: String;
begin
  Dir := ExpandConstant('{app}');
  Result := Dir;
  if FileExists(Dir + '\portable.marker') then
    Exit;
  Parent := ExtractFileDir(Dir);
  if (CompareText(ExtractFileName(Dir), 'App') = 0) and
     FileExists(Parent + '\portable.marker') then
    Result := Parent;
end;

function ShouldSkipPage(PageID: Integer): Boolean;
begin
  if PageID = wpSelectDir then
    Result := not IsPortableInstall()
  else if (PageID = wpSelectTasks) and IsPortableInstall() then
    Result := True
  else
    Result := False;
end;

// True when `.apk` has no default ProgID, or Gesher's: HKCR is the merged
// per-user and per-machine view, so another app's machine-wide association
// counts too.
function ApkUnclaimed(): Boolean;
var
  ProgId: String;
begin
  if not RegQueryStringValue(HKEY_CLASSES_ROOT, '.apk', '', ProgId) then
    ProgId := '';
  Result := (ProgId = '') or (CompareText(ProgId, ApkProgId) = 0);
end;

// The same for a bundle extension and Gesher.Xapk.
function BundleUnclaimed(Ext: String): Boolean;
var
  ProgId: String;
begin
  if not RegQueryStringValue(HKEY_CLASSES_ROOT, Ext, '', ProgId) then
    ProgId := '';
  Result := (ProgId = '') or (CompareText(ProgId, BundleProgId) = 0);
end;

// Removes a per-user extension's default while it still names ProgId.
procedure RemoveDefault(Key, ProgId: String);
var
  Value: String;
begin
  if RegQueryStringValue(HKEY_CURRENT_USER, Key, '', Value) and
     (CompareText(Value, ProgId) = 0) then
    RegDeleteValue(HKEY_CURRENT_USER, Key, '');
  RegDeleteKeyIfEmpty(HKEY_CURRENT_USER, Key);
end;

// The Microsoft Edge WebView2 Runtime's registration (per machine or per user).
function WebView2Installed(): Boolean;
var
  Key, Version: String;
begin
  Key := 'SOFTWARE\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}';
  Result := False;
  if RegQueryStringValue(HKEY_LOCAL_MACHINE, 'SOFTWARE\WOW6432Node\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}', 'pv', Version) or
     RegQueryStringValue(HKEY_LOCAL_MACHINE, Key, 'pv', Version) or
     RegQueryStringValue(HKEY_CURRENT_USER, Key, 'pv', Version) then
    Result := (Version <> '') and (Version <> '0.0.0.0');
end;

// microG staged in this user's Gesher profile by gesher-app-microg.ps1: its
// marker and GmsCore's APK slot (the profile Setup's own uninstall removes).
function MicrogProfile(): String;
begin
  Result := ExpandConstant('{localappdata}\Gesher');
end;

function MicrogVersionFile(): String;
begin
  Result := MicrogProfile() + '\microg.release';
end;

function MicrogInstalled(): Boolean;
begin
  Result := FileExists(MicrogProfile() + '\microg.enabled') and
            FileExists(MicrogProfile() + '\system\priv-app\com.google.android.gms\base.apk');
end;

// Installed, but not recorded as the release this Setup downloads (staged by an
// earlier Setup, or from APKs the user passed to gesher-app-microg.ps1).
function MicrogOutdated(): Boolean;
var
  Release: AnsiString;
begin
  Result := MicrogInstalled();
  if Result and LoadStringFromFile(MicrogVersionFile(), Release) then
    Result := Trim(String(Release)) <> '{#MicrogRelease}';
end;

function MicrogSelected(): Boolean;
begin
  Result := WizardIsTaskSelected('microg') or WizardIsTaskSelected('microgupdate');
end;

var
  DownloadPage: TDownloadWizardPage;

function OnDownloadProgress(const Url, FileName: String; const Progress, ProgressMax: Int64): Boolean;
begin
  Result := True;
end;

procedure InitializeWizard();
var
  I: Integer;
begin
  DownloadPage := CreateDownloadPage(SetupMessage(msgWizardPreparing), SetupMessage(msgPreparingDesc), @OnDownloadProgress);

  InstallTypePage := CreateInputOptionPage(
    wpWelcome,
    CustomMessage('setup_install_type_title'),
    CustomMessage('setup_install_type_desc'),
    '',
    True,
    False
  );
  InstallTypePage.Add(CustomMessage('setup_install_standard') + #13#10 + '   ' + CustomMessage('setup_install_standard_desc'));
  InstallTypePage.Add(CustomMessage('setup_install_portable') + #13#10 + '   ' + CustomMessage('setup_install_portable_desc'));
  InstallTypePage.SelectedValueIndex := 0;
  for I := 1 to ParamCount do
  begin
    if CompareText(ParamStr(I), '/PORTABLE') = 0 then
    begin
      InstallTypePage.SelectedValueIndex := 1;
      Break;
    end;
  end;
end;

var
  MicrogUpdateOffered: Boolean;

// UsePreviousTasks would restore an earlier run's unchecked update: an outdated
// microG is offered checked each time the tasks page first shows; the user can
// still clear it.
procedure CurPageChanged(CurPageID: Integer);
begin
  if (CurPageID = wpFinished) and PortableFinalizeFailed then
  begin
    // Inno catches ssPostInstall exceptions and otherwise shows its success page.
    WizardForm.FinishedHeadingLabel.Caption := SetupMessage(msgErrorTitle);
    WizardForm.FinishedLabel.Caption := CustomMessage('setup_portable_write_failed');
  end;
  // Silent runs keep /TASKS, /MERGETASKS and the previous choice as given.
  if (CurPageID = wpSelectTasks) and not MicrogUpdateOffered and not WizardSilent() then
  begin
    MicrogUpdateOffered := True;
    if MicrogOutdated() then
      WizardSelectTasks('microgupdate');
  end;
end;

var
  // Optional downloads that failed in an interactive run: the user was told, and
  // the post-install step skips them instead of fetching the same URL again.
  WebView2Skipped, MicrogSkipped, AuroraSkipped: Boolean;

// Downloads one file into {tmp} unless it is already there; a failure is logged
// and returns False. DownloadPage.Download stops at the first failed file, so each
// optional component gets its own call and one blocked URL does not stop the rest.
function DownloadOptional(const Url, FileName: String; var Cancelled, Failed: Boolean;
  var Error: String): Boolean;
begin
  Result := FileExists(ExpandConstant('{tmp}\' + FileName));
  if Result or Cancelled then
    Exit;
  DownloadPage.Clear;
  DownloadPage.Add(Url, FileName, '');
  try
    DownloadPage.Download;
    Result := True;
  except
    if DownloadPage.AbortedByUser then
    begin
      Log('Download cancelled by user.');
      Cancelled := True;
    end
    else
    begin
      Log('Optional download of ' + FileName + ' failed: ' + GetExceptionMessage);
      Failed := True;
      if Error = '' then
        Error := GetExceptionMessage;
    end;
  end;
end;

function NextButtonClick(CurPageID: Integer): Boolean;
var
  Cancelled, Failed: Boolean;
  Error, Skipped: String;
begin
  Result := True;
  if (CurPageID <> wpReady) or IsPortableInstall() then
    Exit;
  WebView2Skipped := False;
  MicrogSkipped := False;
  AuroraSkipped := False;
  if not ((WizardIsTaskSelected('webview2') and not FileExists(ExpandConstant('{tmp}\MicrosoftEdgeWebview2Setup.exe'))) or
          (MicrogSelected() and not (FileExists(ExpandConstant('{tmp}\com.google.android.gms.apk')) and
                                     FileExists(ExpandConstant('{tmp}\com.android.vending.apk')) and
                                     FileExists(ExpandConstant('{tmp}\com.google.android.gsf.apk')))) or
          (WizardIsTaskSelected('aurora') and not FileExists(ExpandConstant('{tmp}\AuroraStore.apk')))) then
    Exit;

  Cancelled := False;
  Error := '';
  Skipped := '';
  DownloadPage.Show;
  try
    if WizardIsTaskSelected('webview2') then
    begin
      Failed := False;
      DownloadOptional('https://go.microsoft.com/fwlink/p/?LinkId=2124703',
        'MicrosoftEdgeWebview2Setup.exe', Cancelled, Failed, Error);
      if Failed then
      begin
        WebView2Skipped := True;
        Skipped := Skipped + '  - Microsoft Edge WebView2' + #13#10;
      end;
    end;
    if MicrogSelected() then
    begin
      // The three microG APKs are one component: the rest are not fetched once one fails.
      Failed := False;
      if DownloadOptional('https://github.com/microg/GmsCore/releases/download/v0.3.17.252432/com.google.android.gms-252432034.apk',
           'com.google.android.gms.apk', Cancelled, Failed, Error) then
        if DownloadOptional('https://github.com/microg/GmsCore/releases/download/v0.3.17.252432/com.android.vending-84022634.apk',
             'com.android.vending.apk', Cancelled, Failed, Error) then
          DownloadOptional('https://github.com/microg/GsfProxy/releases/download/v0.1.0/GsfProxy.apk',
            'com.google.android.gsf.apk', Cancelled, Failed, Error);
      if Failed then
      begin
        MicrogSkipped := True;
        Skipped := Skipped + '  - microG' + #13#10;
      end;
    end;
    if WizardIsTaskSelected('aurora') then
    begin
      Failed := False;
      DownloadOptional('https://auroraoss.com/downloads/AuroraStore/Release/AuroraStore-4.8.5.apk',
        'AuroraStore.apk', Cancelled, Failed, Error);
      if Failed then
      begin
        AuroraSkipped := True;
        Skipped := Skipped + '  - Aurora Store' + #13#10;
      end;
    end;
  finally
    DownloadPage.Hide;
  end;

  if Cancelled then
  begin
    WebView2Skipped := False;
    MicrogSkipped := False;
    AuroraSkipped := False;
    Result := False;
  end
  else if Skipped <> '' then
  begin
    if WizardSilent() then
    begin
      // A silent update (the microG update is on by default) goes on as before:
      // each post-install step retries or skips its own download.
      WebView2Skipped := False;
      MicrogSkipped := False;
      AuroraSkipped := False;
    end
    else
      // Setup goes on without the components it could not download (a filtered
      // or offline network): only those are skipped, and the user is told which.
      MsgBox(FmtMessage(CustomMessage('setup_download_skipped'), [Skipped, Error]),
        mbInformation, MB_OK);
  end;
end;

// The WebView2 task: Microsoft's bootstrapper installs the Evergreen runtime.
procedure InstallWebView2();
var
  Code: Integer;
  InstallerPath: String;
begin
  InstallerPath := ExpandConstant('{tmp}\MicrosoftEdgeWebview2Setup.exe');
  if not FileExists(InstallerPath) then
  begin
    try
      DownloadTemporaryFile('https://go.microsoft.com/fwlink/p/?LinkId=2124703',
        'MicrosoftEdgeWebview2Setup.exe', '', nil);
    except
      Log('WebView2 Runtime download failed: ' + GetExceptionMessage);
      Exit;
    end;
  end;
  WizardForm.StatusLabel.Caption := CustomMessage('setup_installing_webview2');
  if not Exec(InstallerPath, '/silent /install', '',
              SW_HIDE, ewWaitUntilTerminated, Code) then
    Log('WebView2 bootstrapper did not start');
end;

// The icon handler an earlier version installed, which Explorer (and any program
// whose file dialog showed an APK) keeps loaded: a loaded DLL cannot be replaced
// but can be renamed, so it is moved aside and the new one written in its place;
// those processes go on with the old copy until they end. Copies moved aside by
// earlier updates are deleted once nothing has them loaded.
procedure MoveShellExtAside();
var
  Dir, Old: String;
  Find: TFindRec;
begin
  Dir := ExpandConstant('{app}');
  if FindFirst(Dir + '\gesher_shellext.*.old', Find) then
  begin
    try
      repeat
        DeleteFile(Dir + '\' + Find.Name);
      until not FindNext(Find);
    finally
      FindClose(Find);
    end;
  end;
  if FileExists(Dir + '\gesher_shellext.dll') and not DeleteFile(Dir + '\gesher_shellext.dll') then
  begin
    Old := Dir + '\gesher_shellext.' + GetDateTimeString('yyyymmddhhnnsszzz', #0, #0) + '.old';
    if not RenameFile(Dir + '\gesher_shellext.dll', Old) then
      Log('Could not move the loaded gesher_shellext.dll aside');
  end;
end;

// Match the installed launcher's explicit profile and portable-marker rules.
// No profile is created or inspected recursively during this preflight.
function LauncherProfile(): String;
begin
  Result := GetEnv('GESHER_PROFILE');
  if Result <> '' then
    Result := ExpandFileName(Result)
  else if FileExists(PortableRoot() + '\portable.marker') then
    Result := PortableRoot() + '\Data'
  else
  begin
    Result := GetEnv('LOCALAPPDATA');
    if Result = '' then
      Result := GetEnv('USERPROFILE') + '\AppData\Local';
    Result := ExpandFileName(Result + '\Gesher');
  end;
end;

// An update replaces files used by the private device and any standalone
// policy owner. Both must retire before the machine runtime or files change.
function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Launcher, Profile, RuntimeLog, RuntimeSetup: String;
  RuntimeLines: TArrayOfString;
  Code, I, FirstLine: Integer;
  RuntimeInstalled: Boolean;
begin
  Result := '';
  if IsPortableInstall() and FileExists(ExpandConstant('{app}\unins000.exe')) then
  begin
    Result := CustomMessage('setup_portable_existing_install');
    Exit;
  end;
  if not IsPortableInstall() and FileExists(PortableRoot() + '\portable.marker') then
  begin
    Result := CustomMessage('setup_standard_existing_portable');
    Exit;
  end;
  Launcher := ExpandConstant('{app}\gesher-app.cmd');
  if FileExists(Launcher) then
  begin
    Exec(ExpandConstant('{cmd}'), '/d /c ""' + Launcher + '" shutdown"', '', SW_HIDE,
      ewWaitUntilTerminated, Code);
    Profile := LauncherProfile();
    // The candidate observer is independent of the previous launcher version.
    // It skips definitely stale records, retains every exact live generation,
    // asks the installed authenticated owner to retire, and waits those same
    // process objects. It never kills a PID or changes a process's permissions.
    ExtractTemporaryFile('gesher-standalone-retirement.ps1');
    Code := -1;
    if not ExecAndLogOutput(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
        '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' +
        ExpandConstant('{tmp}\gesher-standalone-retirement.ps1') +
        '" -ProfileDirectory "' + Profile + '" -LauncherPath "' + Launcher + '"',
        '', SW_HIDE, ewWaitUntilTerminated, Code, nil) or (Code <> 0) then
    begin
      Result := 'Gesher could not retire the standalone policy owner (Windows/launcher error ' +
        IntToStr(Code) + '). Close applications started with --single-process and retry. ' +
        'If the installed version does not support standalone shutdown, wait for its idle owner to exit. ' +
        'The machine runtime and installed files have not been changed.';
      Exit;
    end;
  end;
  if not IsPortableInstall() then
  begin
    // Stage this installer's candidate files, not a previous installed version.
    // Inno preserves the literal {app} directory beneath {tmp}; the elevated
    // child reads its shared inputs relative to its own source directory and
    // verifies their compiled hashes while copying. Setup removes this staging
    // tree on exit, including cancellation/failure. Portable extraction itself
    // still does not install the machine runtime.
    ExtractTemporaryFiles('{app}\*');
    RuntimeSetup := ExpandConstant('{tmp}\') + '{app}\protected-runtime-setup.exe';
    RuntimeLog := ExpandConstant('{tmp}\protected-runtime-setup.log');
    Code := -1;
    RuntimeInstalled := ShellExec('runas', RuntimeSetup,
        '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG="' + RuntimeLog + '"',
        '', SW_HIDE, ewWaitUntilTerminated, Code);
    // Preserve the elevated child's actual failure before Setup removes its
    // temporary directory. This log is diagnostic, never admission evidence.
    if LoadStringsFromFile(RuntimeLog, RuntimeLines) then
    begin
      FirstLine := GetArrayLength(RuntimeLines) - 120;
      if FirstLine < 0 then FirstLine := 0;
      for I := FirstLine to GetArrayLength(RuntimeLines) - 1 do
        Log('Protected runtime Setup: ' + RuntimeLines[I]);
    end;
    if not RuntimeInstalled or (Code <> 0) then
    begin
      Result := 'The protected Android runtime was not installed (Windows/Setup error ' + IntToStr(Code) + '). ' +
        'Gesher requires the machine runtime and all-users WebView2; retry after completing Windows consent.';
      Exit;
    end;
  end;
  MoveShellExtAside();
  Result := '';
end;

function PathEntries(): String;
begin
  if not RegQueryStringValue(HKEY_CURRENT_USER, EnvKey, 'Path', Result) then
    Result := '';
end;

function HasEntry(Path, Dir: String): Boolean;
begin
  Result := Pos(';' + Uppercase(Dir) + ';', ';' + Uppercase(Path) + ';') > 0;
end;

procedure InstallMicrogAndStore();
var
  Code: Integer;
  Params, TmpDir: String;
begin
  TmpDir := ExpandConstant('{tmp}');
  Params := '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "' +
            ExpandConstant('{app}\gesher-app-microg.ps1') + '"';
  if MicrogSelected() and not MicrogSkipped then
  begin
    // All three APKs, or none: a silent run goes on after a partial download.
    if FileExists(TmpDir + '\com.google.android.gms.apk') and
       FileExists(TmpDir + '\com.android.vending.apk') and
       FileExists(TmpDir + '\com.google.android.gsf.apk') then
      Params := Params + ' -GmsCoreApk "' + TmpDir + '\com.google.android.gms.apk"' +
                         ' -CompanionApk "' + TmpDir + '\com.android.vending.apk"' +
                         ' -GsfProxyApk "' + TmpDir + '\com.google.android.gsf.apk"' +
                         ' -Release {#MicrogRelease}'
    else
      Params := Params + ' -AutoDownload';
  end
  else
    Params := Params + ' -StoreOnly';

  if WizardIsTaskSelected('aurora') and not AuroraSkipped then
  begin
    if FileExists(TmpDir + '\AuroraStore.apk') then
      Params := Params + ' -InstallStore -StoreApk "' + TmpDir + '\AuroraStore.apk"'
    else
      Params := Params + ' -InstallStore';
  end;

  WizardForm.StatusLabel.Caption := CustomMessage('setup_configuring_microg');
  // gesher-app-microg.ps1 records the staged release (microg.release) itself.
  if not Exec('powershell.exe', Params, ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, Code) or (Code <> 0) then
    Log('microG setup exited with code ' + IntToStr(Code));
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Path, Dir, MarkerPath, DataPath, LaunchPath, GesherExePath: String;
begin
  if CurStep = ssPostInstall then
  begin
    if not IsPortableInstall() then
    begin
      if WizardIsTaskSelected('webview2') and not WebView2Skipped then
        InstallWebView2();
      if (MicrogSelected() and not MicrogSkipped) or
         (WizardIsTaskSelected('aurora') and not AuroraSkipped) then
        InstallMicrogAndStore();
      Path := PathEntries();
      Dir := ExpandConstant('{app}');
      if not HasEntry(Path, Dir) then
      begin
        if (Path <> '') and (Copy(Path, Length(Path), 1) <> ';') then
          Path := Path + ';';
        RegWriteExpandStringValue(HKEY_CURRENT_USER, EnvKey, 'Path', Path + Dir);
      end;
    end
    else
    begin
      // Keep failure sticky if a helper raises before it can return False.
      PortableFinalizeFailed := True;
      Dir := PortableRoot();
      MarkerPath := Dir + '\portable.marker';
      DataPath := Dir + '\Data';
      LaunchPath := ExpandConstant('{app}\gesher-launch.exe');
      GesherExePath := Dir + '\Gesher.exe';
      if not SaveStringToFile(MarkerPath, '', False) or not ForceDirectories(DataPath) or
         not FileCopy(LaunchPath, GesherExePath, False) then
        RaiseException(CustomMessage('setup_portable_write_failed'));
      PortableFinalizeFailed := False;
    end;
  end;
end;

function GetCustomSetupExitCode(): Integer;
begin
  // An exception after installation does not make Inno's exit status fail.
  // Report the incomplete portable layout to silent callers and the updater.
  if PortableFinalizeFailed then
    Result := 1
  else
    Result := 0;
end;

// The apps' AppUserModelIDs (Gesher.App.<package>, registered for their toasts by
// the system server, ADR 0038/0051) go with Gesher.
procedure RemoveAppIds();
var
  Names: TArrayOfString;
  I: Integer;
begin
  if RegGetSubkeyNames(HKEY_CURRENT_USER, 'Software\Classes\AppUserModelId', Names) then
    for I := 0 to GetArrayLength(Names) - 1 do
      if Pos('Gesher.App.', Names[I]) = 1 then
        RegDeleteKeyIncludingSubkeys(HKEY_CURRENT_USER, 'Software\Classes\AppUserModelId\' + Names[I]);
end;

// The apps' URL protocols (their custom schemes, registered by gesher-app install,
// com.gesher.app.shell.AppShell) go with Gesher: the keys of HKCU\Software\Classes
// with a GesherPackage value, and no other.
procedure RemoveUrlProtocols();
var
  Names: TArrayOfString;
  I: Integer;
begin
  if RegGetSubkeyNames(HKEY_CURRENT_USER, 'Software\Classes', Names) then
    for I := 0 to GetArrayLength(Names) - 1 do
      if (Copy(Names[I], 1, 1) <> '.') and
         RegValueExists(HKEY_CURRENT_USER, 'Software\Classes\' + Names[I], 'GesherPackage') then
        RegDeleteKeyIncludingSubkeys(HKEY_CURRENT_USER, 'Software\Classes\' + Names[I]);
end;

// Whether the raw value of a Java properties file (Properties.store: '\' escapes,
// \uXXXX for characters outside ASCII) names the path S; ASCII letters in any case.
function PropertyNames(const Raw, S: String): Boolean;
var
  I, J, Code, Want: Integer;
begin
  Result := False;
  I := 1;
  J := 1;
  while I <= Length(Raw) do
  begin
    if J > Length(S) then Exit;
    Code := Ord(Raw[I]);
    if (Raw[I] = '\') and (I < Length(Raw)) then
    begin
      I := I + 1;
      Code := Ord(Raw[I]);
      if (Raw[I] = 'u') and (I + 4 <= Length(Raw)) then
      begin
        Code := StrToIntDef('$' + Copy(Raw, I + 1, 4), -1);
        I := I + 4;
      end
      else if Raw[I] = 't' then Code := 9
      else if Raw[I] = 'n' then Code := 10
      else if Raw[I] = 'r' then Code := 13
      else if Raw[I] = 'f' then Code := 12;
    end;
    Want := Ord(S[J]);
    if (Code >= 97) and (Code <= 122) then Code := Code - 32;
    if (Want >= 97) and (Want <= 122) then Want := Want - 32;
    if Code <> Want then Exit;
    I := I + 1;
    J := J + 1;
  end;
  Result := J > Length(S);
end;

// Collect the same identity receipts from the published desktop profile and
// older standalone app-data layouts. Neither layout authorizes a path by itself.
procedure ReadDesktopLinkRecords(Data, RecordPath: String; var Links, Receipts: TArrayOfString);
var
  Link, Receipt: String;
  Lines: TArrayOfString;
  Find: TFindRec;
  I, J, Count: Integer;
  Valid: Boolean;
begin
  Count := GetArrayLength(Links);
  if FindFirst(Data + '\*', Find) then
  begin
    try
      repeat
        if ((Find.Attributes and FILE_ATTRIBUTE_DIRECTORY) <> 0) and
           (Find.Name <> '.') and (Find.Name <> '..') and
           LoadStringsFromFile(Data + '\' + Find.Name + '\' + RecordPath, Lines) then
        begin
          Link := '';
          Receipt := '';
          for I := 0 to GetArrayLength(Lines) - 1 do
          begin
            if Copy(Lines[I], 1, 13) = 'desktop_link=' then
              Link := Copy(Lines[I], 14, Length(Lines[I]));
            if Copy(Lines[I], 1, 21) = 'desktop_link_receipt=' then
              Receipt := Copy(Lines[I], 22, Length(Lines[I]));
          end;
          Valid := Length(Receipt) = 112;
          for J := 1 to Length(Receipt) do
            if Pos(Receipt[J], '0123456789abcdef') = 0 then Valid := False;
          if (Link <> '') and Valid then
          begin
            SetArrayLength(Links, Count + 1);
            SetArrayLength(Receipts, Count + 1);
            Links[Count] := Link;
            Receipts[Count] := Receipt;
            Count := Count + 1;
          end;
        end;
      until not FindNext(Find);
    finally
      FindClose(Find);
    end;
  end;
end;

// The desktop shortcuts the user asked for when installing apps go with Gesher:
// a .lnk directly in this user's Desktop with its matching recorded identity.
// Run before [UninstallDelete] removes {localappdata}\Gesher.
procedure RemoveDesktopLinks();
var
  Desktop, Launcher: String;
  Links, Receipts: TArrayOfString;
  Find: TFindRec;
  I, Count, Code: Integer;
begin
  ReadDesktopLinkRecords(ExpandConstant('{localappdata}\Gesher\public-shell'),
    'shortcut.properties', Links, Receipts);
  ReadDesktopLinkRecords(ExpandConstant('{localappdata}\Gesher\data\data'),
    'gesher-shell\shortcut.properties', Links, Receipts);
  Count := GetArrayLength(Links);
  if Count = 0 then Exit;
  Desktop := ExpandConstant('{userdesktop}');
  Launcher := ExpandConstant('{app}\gesher-launch.exe');
  if not FileExists(Launcher) then Exit;
  if (Desktop = '') or not FindFirst(AddBackslash(Desktop) + '*.lnk', Find) then Exit;
  try
    repeat
      if ((Find.Attributes and FILE_ATTRIBUTE_DIRECTORY) = 0) and
         (CompareText(ExtractFileExt(Find.Name), '.lnk') = 0) then
        for I := 0 to Count - 1 do
          if PropertyNames(Links[I], AddBackslash(Desktop) + Find.Name) then
          begin
            // Gesher verifies and marks the same opened file for deletion.
            if Exec(Launcher, '--remove-desktop-shortcut "' + AddBackslash(Desktop) +
                Find.Name + '" ' + Receipts[I], '', SW_HIDE, ewWaitUntilTerminated, Code) and
               (Code = 0) then Break;
          end;
    until not FindNext(Find);
  finally
    FindClose(Find);
  end;
end;

function SetFileAttributesW(FileName: String; Attributes: Cardinal): Integer;
  external 'SetFileAttributesW@kernel32.dll stdcall';

// Installed and staged application code is published read-only (the dynamic-code rule
// of Android 14, patches/art/0810). [UninstallDelete] does not rely on its deleting
// read-only files: the attribute is cleared first, without following reparse points.
procedure ClearReadOnlyTree(Dir: String);
var
  Find: TFindRec;
  Path: String;
begin
  if FindFirst(AddBackslash(Dir) + '*', Find) then
  begin
    try
      repeat
        if (Find.Name <> '.') and (Find.Name <> '..') and ((Find.Attributes and $400) = 0) then
        begin
          Path := AddBackslash(Dir) + Find.Name;
          if (Find.Attributes and FILE_ATTRIBUTE_DIRECTORY) <> 0 then
            ClearReadOnlyTree(Path)
          else if (Find.Attributes and FILE_ATTRIBUTE_READONLY) <> 0 then
            if SetFileAttributesW(Path, Find.Attributes - FILE_ATTRIBUTE_READONLY) = 0 then
              Log('Could not clear the read-only attribute of ' + Path);
        end;
      until not FindNext(Find);
    finally
      FindClose(Find);
    end;
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Path, Dir: String;
  P: Integer;
begin
  if CurUninstallStep = usUninstall then
  begin
    RemoveDesktopLinks();
    ClearReadOnlyTree(ExpandConstant('{localappdata}\Gesher\system'));
    ClearReadOnlyTree(ExpandConstant('{localappdata}\Gesher\data\app'));
    ClearReadOnlyTree(ExpandConstant('{localappdata}\Gesher\data\standalone-code'));
  end;
  if CurUninstallStep = usPostUninstall then
  begin
    RemoveAppIds();
    RemoveUrlProtocols();
    RemoveDefault(ApkKey, ApkProgId);
    RemoveDefault('Software\Classes\.xapk', BundleProgId);
    RemoveDefault('Software\Classes\.apks', BundleProgId);
    RemoveDefault('Software\Classes\.apkm', BundleProgId);
    RemoveDefault('Software\Classes\.apk+', BundleProgId);
    Path := PathEntries();
    Dir := ExpandConstant('{app}');
    if HasEntry(Path, Dir) then
    begin
      Path := ';' + Path + ';';
      P := Pos(';' + Uppercase(Dir) + ';', Uppercase(Path));
      Delete(Path, P, Length(Dir) + 1);
      Path := Copy(Path, 2, Length(Path) - 2);
      RegWriteExpandStringValue(HKEY_CURRENT_USER, EnvKey, 'Path', Path);
    end;
  end;
end;
