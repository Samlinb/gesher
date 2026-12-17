# Architecture decision records

This is the index of every file in this directory. The number, title and file come
from each file. The status is a short reading of the file's own `Status` line, which
is the source of truth: open the file for its scope, dates and CI evidence.

Statuses in use: accepted, proposed, superseded, decided by the maintainer, source
candidate, scoped correction verified. "Accepted for ..." means the file accepts part
of its scope and says which; "part superseded" means a later decision replaced part
of an accepted file.

## Numbers used by more than one file

Five numbers are used by more than one file on main at `4f84a75`: 0088, 0091, 0092,
0093 and 0098 (counts at `5769a4e5` and `6460d0e` found the first four; 0098 came
after). They are marked with † below.

| Number | Files |
|---|---|
| 0088 | [one window per app](0088-one-window-per-app.md), [AF_UNIX credentials](0088-unix-socket-credentials-and-descriptors.md) |
| 0091 | [APK bundle selection](0091-apk-bundle-selection.md), [Biometric and device-credential authentication](0091-biometric-and-device-credential-via-windows-hello.md) |
| 0092 | [arm64 guest fork](0092-arm64-guest-fork.md), [telephony cellular modem](0092-telephony-cellular-modem.md) |
| 0093 | [ptrace between processes](0093-cross-process-ptrace.md), [passkeys](0093-passkeys-windows-webauthn.md), [Wi-Fi profiles](0093-wifi-connections-through-windows-profiles.md) |
| 0098 | [App Widgets](0098-app-widgets-gesher-widgets-host.md), [ART symbol layer](0098-art-symbol-layer.md), [battery optimization exemptions](0098-battery-optimization-exemption.md) |

These collide because each track picks its number without knowing what other tracks
picked. [`docs/handoff/track-rules.md`](../handoff/track-rules.md) tells a track to
number a new record from 0014 upward and to put the track name in the file name "to
avoid collisions"; "the coordinator renumbers if needed". The file name stays unique,
but the number does not. A link by number alone, such as "ADR 0093", is ambiguous for
these five.

Nothing here renumbers a file or changes that rule. Whether and how to renumber is the
maintainers' decision, and the question is raised in the architecture RFC
([gesher-runtime/gesher#713](https://github.com/gesher-runtime/gesher/issues/713)).

Numbers 0063, 0069, 0071 and 0072 have no file.

## Index

| Number | Title | Status | File |
|---|---|---|---|
| 0001 | License: Apache 2.0 (Superseded) | superseded | [0001-license.md](0001-license.md) |
| 0002 | Toolchain: llvm-mingw (clang, UCRT) | accepted | [0002-toolchain.md](0002-toolchain.md) |
| 0003 | CI does the building | accepted | [0003-ci-first.md](0003-ci-first.md) |
| 0004 | Building AOSP code with CMake, overlays and patches | accepted | [0004-build-system.md](0004-build-system.md) |
| 0005 | gesher-base: a POSIX layer instead of `#ifdef _WIN32` in AOSP | accepted | [0005-posix-layer.md](0005-posix-layer.md) |
| 0006 | Calling convention and thread register for ART's assembly | accepted | [0006-managed-abi.md](0006-managed-abi.md) |
| 0007 | Building the boot class path from libcore | accepted | [0007-boot-class-path.md](0007-boot-class-path.md) |
| 0008 | Linux errno numbering in gesher-base | accepted | [0008-linux-abi.md](0008-linux-abi.md) |
| 0009 | Sockets as file descriptors in gesher-base | accepted | [0009-socket-fds.md](0009-socket-fds.md) |
| 0010 | Linux paths on Windows | accepted | [0010-paths.md](0010-paths.md) |
| 0011 | libcore's native libraries, linked in | accepted | [0011-libcore-natives.md](0011-libcore-natives.md) |
| 0012 | The framework, headless | accepted | [0012-headless-framework.md](0012-headless-framework.md) |
| 0013 | The framework's natives, linked in | accepted | [0013-framework-natives.md](0013-framework-natives.md) |
| 0014 | %fs for bionic's TLS in loaded Android libraries | accepted (WRFSBASE part superseded within the file) | [0014-native-libs-fs-base.md](0014-native-libs-fs-base.md) |
| 0015 | Binder across processes: /dev/binder over a broker process | accepted | [0015-services-binder-ipc.md](0015-services-binder-ipc.md) |
| 0016 | libutils, libcutils and libandroidfw in full, tested by AOSP's tests | accepted | [0016-libs-core-libraries-in-full.md](0016-libs-core-libraries-in-full.md) |
| 0017 | JNI for an app's ELF libraries: dlopen hook and System V proxies | accepted | [0017-native-libs-jni-bridge.md](0017-native-libs-jni-bridge.md) |
| 0018 | ANGLE: upstream at AOSP's commit, built with its own GN build on Windows | accepted | [0018-angle-build.md](0018-angle-build.md) |
| 0019 | A system server of Gesher's own, with the framework's parser and AIDL stubs | accepted | [0019-services-system-server.md](0019-services-system-server.md) |
| 0020 | libandroid and the rest of libc for an app's ELF libraries | accepted | [0020-native-libs-libandroid.md](0020-native-libs-libandroid.md) |
| 0021 | Graphics: the Win32 window and Win32Surface | accepted | [0021-graphics-win32-window.md](0021-graphics-win32-window.md) |
| 0022 | Fonts: where the system fonts live and how the framework gets them | accepted | [0022-fonts-system-font-map.md](0022-fonts-system-font-map.md) |
| 0023 | The NDK's graphics for an app's ELF libraries: ANativeWindow and EGL/GLES over ANGLE | accepted | [0023-native-libs-ndk-graphics.md](0023-native-libs-ndk-graphics.md) |
| 0024 | The app process attached to the system server, on the framework's client path | accepted | [0024-services-app-process.md](0024-services-app-process.md) |
| 0025 | The rest of the app model in Gesher's system server | accepted | [0025-services-app-components.md](0025-services-app-components.md) |
| 0026 | A persistent Gesher device: one system server, installed packages, processes on demand | accepted | [0026-services-persistent-device.md](0026-services-persistent-device.md) |
| 0027 | Input: InputChannel over gesher-base, Win32 messages to Android events | accepted | [0027-input-channel-and-win32-translation.md](0027-input-channel-and-win32-translation.md) |
| 0028 | Installed apps as Windows apps: Start menu shortcuts, icons, AppUserModelIDs | accepted | [0028-shell-start-menu-apps.md](0028-shell-start-menu-apps.md) |
| 0029 | Graphics: an app's windows are drawn by its own process | accepted | [0029-graphics-app-windows.md](0029-graphics-app-windows.md) |
| 0030 | hwui's SkiaGL pipeline over ANGLE | accepted | [0030-angle-hwui-skiagl.md](0030-angle-hwui-skiagl.md) |
| 0031 | Boot image: dex2oat on Windows, no compiled code | accepted | [0031-boot-image-dex2oat-on-windows.md](0031-boot-image-dex2oat-on-windows.md) |
| 0032 | NativeActivity, AInputQueue and AChoreographer for an app's ELF libraries | accepted | [0032-native-libs-native-activity.md](0032-native-libs-native-activity.md) |
| 0033 | Compiled code on Windows: nterp, AOT and the JIT | accepted | [0033-codegen-compiled-code-on-windows.md](0033-codegen-compiled-code-on-windows.md) |
| 0034 | End-to-end tests with real apps, and a device without hardware | accepted | [0034-e2e-real-apps.md](0034-e2e-real-apps.md) |
| 0035 | Android ELF executables as Windows processes | accepted | [0035-exec-elf-processes.md](0035-exec-elf-processes.md) |
| 0036 | Stack overflow, compiled JNI stubs and placeholder mappings | accepted | [0036-stack-overflow-jni-stubs-mappings.md](0036-stack-overflow-jni-stubs-mappings.md) |
| 0037 | Networking: Conscrypt over BoringSSL, Windows' trust store, connectivity from Windows | accepted | [0037-net-networking.md](0037-net-networking.md) |
| 0038 | Device-state services backed by Windows: alarms, jobs, clipboard, toasts, power | accepted | [0038-devsvc-windows-backed-services.md](0038-devsvc-windows-backed-services.md) |
| 0039 | Windows' text input as the input method, in the windows' process | accepted | [0039-ime-windows-text-input.md](0039-ime-windows-text-input.md) |
| 0040 | Popups: dialogs, menus and toasts are owned popup windows | accepted | [0040-popups-owned-popup-windows.md](0040-popups-owned-popup-windows.md) |
| 0041 | WebView: android.webkit.WebView on Microsoft Edge WebView2 | accepted | [0041-webview-webview2.md](0041-webview-webview2.md) |
| 0042 | Media: an audio engine per app process, AOSP's extractors and open codecs, Media Foundation for the rest | accepted | [0042-media-audio-engine-and-codecs.md](0042-media-audio-engine-and-codecs.md) |
| 0043 | Device APIs over Windows' location, sensor and camera APIs (devices track) | accepted | [0043-devices-hardware-apis.md](0043-devices-hardware-apis.md) |
| 0044 | Right to left, further scripts and the locale: bundled Noto where small, Windows' fonts in place, Windows' languages | accepted | [0044-rtl-scripts-and-locale.md](0044-rtl-scripts-and-locale.md) |
| 0045 | Other drives, the path calls, /proc, time zones, inotify and processes in gesher-base | accepted | [0045-posix-paths-tz-procfs.md](0045-posix-paths-tz-procfs.md) |
| 0046 | Gesher's own system server is the system services; services.jar stays out | accepted | [0046-services-own-server-closes-system-services.md](0046-services-own-server-closes-system-services.md) |
| 0047 | arm64 translation: dynarmic, in a proxy DLL, guest sharing the host address space | accepted | [0047-arm64-translation.md](0047-arm64-translation.md) |
| 0048 | Lifecycle: visibility, minimize, resize, translucent popups | accepted | [0048-lifecycle-translucency.md](0048-lifecycle-translucency.md) |
| 0049 | Locales: per-app locales in Gesher's server, Windows' setting changes as configuration changes, formats as regional preferences | accepted | [0049-locale-per-app-and-formats.md](0049-locale-per-app-and-formats.md) |
| 0050 | WebView: the rest of android.webkit on WebView2 | accepted | [0050-webview2-completeness.md](0050-webview2-completeness.md) |
| 0051 | Device services, completed: toast activation, the vibrator, content triggers, sleep, time zones, the legacy camera, a camera app | accepted | [0051-hwsvc2-device-services-completion.md](0051-hwsvc2-device-services-completion.md) |
| 0052 | Video: Media Foundation decoders, MediaCodec, surfaces drawn by hwui | accepted | [0052-media-video.md](0052-media-video.md) |
| 0053 | Orientation per task, multi-resume, minimized tasks, IME insets | accepted | [0053-windows3-orientation-multiresume.md](0053-windows3-orientation-multiresume.md) |
| 0054 | App dexopt, JIT profiles, app images and a profile-guided boot image | accepted | [0054-aot2-app-images-and-profiles.md](0054-aot2-app-images-and-profiles.md) |
| 0055 | Native processes from native code | accepted | [0055-exec2-native-processes.md](0055-exec2-native-processes.md) |
| 0056 | Child surfaces and textures (surfaces track) | accepted for one stage | [0056-surfaces-child-surfaces-and-textures.md](0056-surfaces-child-surfaces-and-textures.md) |
| 0057 | native2: the shim's gaps, the platform's libraries by dlopen, flock and links | accepted | [0057-native2-shim-and-filesystem.md](0057-native2-shim-and-filesystem.md) |
| 0058 | androidx.webkit, accessibility over UI Automation, geolocation, Windows' proxy | accepted | [0058-web3-webviewcompat-accessibility-proxy.md](0058-web3-webviewcompat-accessibility-proxy.md) |
| 0059 | Recording: a capture engine, encoders, container writers, MediaRecorder | accepted | [0059-media3-recording-and-encoders.md](0059-media3-recording-and-encoders.md) |
| 0060 | Windows shell execution and Android process tools | proposed | [0060-exec3-shell-and-tools.md](0060-exec3-shell-and-tools.md) |
| 0061 | Text services, IME occlusion and the shared Application display | accepted for a bounded scope | [0061-windows4-tsf-insets-and-application-display.md](0061-windows4-tsf-insets-and-application-display.md) |
| 0062 | native3: remaining NDK APIs and bitmap interoperability | accepted for one stage | [0062-native3-ndk-coverage.md](0062-native3-ndk-coverage.md) |
| 0064 | Native media format and bounded OpenSL contracts | accepted | [0064-media4-native-format-contracts.md](0064-media4-native-format-contracts.md) |
| 0065 | aot3: compilation contexts, install profiles, secondary dex and oatdump | accepted for one stage | [0065-aot3-compilation-contracts.md](0065-aot3-compilation-contracts.md) |
| 0066 | Locale2: persisted supported-locale overrides and selection reconciliation | proposed | [0066-locale2-persisted-config.md](0066-locale2-persisted-config.md) |
| 0067 | arm64-2: guest FPCR rounding and sticky FPSR across native boundaries | accepted for a bounded scope | [0067-arm64-2-fpcr-rounding.md](0067-arm64-2-fpcr-rounding.md) |
| 0068 | Owned Binder scatter/gather pointer transport | source candidate | [0068-binder2-scatter-gather.md](0068-binder2-scatter-gather.md) |
| 0070 | Network interface addresses and remaining resolver contracts | accepted for one stage | [0070-net4-interface-addresses-and-resolver-contracts.md](0070-net4-interface-addresses-and-resolver-contracts.md) |
| 0073 | native3-wide: pinned multibyte and LP64 wide ABI | accepted for a bounded scope | [0073-native3-wide-character-abi.md](0073-native3-wide-character-abi.md) |
| 0074 | Remaining executable, shell, console and log contracts | proposed | [0074-exec4-remaining-process-contracts.md](0074-exec4-remaining-process-contracts.md) |
| 0075 | Use monotonic time for ART elapsed clocks on Windows | accepted | [0075-native3-monotonic-runtime-clocks.md](0075-native3-monotonic-runtime-clocks.md) |
| 0076 | Apply spawn file actions inside the child launcher | proposed | [0076-exec4-ordered-spawn-actions.md](0076-exec4-ordered-spawn-actions.md) |
| 0077 | Expose the linked UnixCopyFile native | accepted for a bounded scope | [0077-libcore-file-copy-native.md](0077-libcore-file-copy-native.md) |
| 0078 | Bound shared CI process and redirected output waits | proposed | [0078-ci-process-wait-bounds.md](0078-ci-process-wait-bounds.md) |
| 0079 | ARM variadic-list conversion | scoped correction verified | [0079-arm64-variadic-list.md](0079-arm64-variadic-list.md) |
| 0080 | Memory footprint: commit only what is used, release what the GC frees | accepted | [0080-memory-footprint.md](0080-memory-footprint.md) |
| 0081 | The device's own processes run nterp and AOT code | accepted | [0081-device-processes-nterp-aot.md](0081-device-processes-nterp-aot.md) |
| 0082 | Cached app processes: provider reference counts and an idle reaper | accepted | [0082-process-idle-reaping.md](0082-process-idle-reaping.md) |
| 0083 | File names with characters Windows reserves | accepted | [0083-reserved-file-name-characters.md](0083-reserved-file-name-characters.md) |
| 0084 | Raw system calls and code that is not on disk | proposed | [0084-native-libs-self-unpacking-code.md](0084-native-libs-self-unpacking-code.md) |
| 0085 | Bluetooth over the host radio (bluetooth track) | accepted | [0085-bluetooth-host-radio.md](0085-bluetooth-host-radio.md) |
| 0086 | A stand-in libart.so for packers that hook ART by symbol | proposed | [0086-packer-art-hooks.md](0086-packer-art-hooks.md) |
| 0087 | Android Settings screens, and stand-in answers that were wrong | accepted (SIM state part superseded by 0094) | [0087-settings-screens-and-default-answers.md](0087-settings-screens-and-default-answers.md) |
| 0088 † | One desktop window per app; its tasks take turns in it | accepted | [0088-one-window-per-app.md](0088-one-window-per-app.md) |
| 0088 † | AF_UNIX credentials and descriptor passing | accepted | [0088-unix-socket-credentials-and-descriptors.md](0088-unix-socket-credentials-and-descriptors.md) |
| 0089 | AHardwareBuffer, ASurfaceControl and EGL native buffers on Windows | accepted for implementation | [0089-hardware-buffers-and-surface-control.md](0089-hardware-buffers-and-surface-control.md) |
| 0090 | Per-package AppContainer isolation of app processes | proposed | [0090-appcontainer-app-isolation.md](0090-appcontainer-app-isolation.md) |
| 0091 † | Which APKs of a bundle an install takes | proposed | [0091-apk-bundle-selection.md](0091-apk-bundle-selection.md) |
| 0091 † | Biometric and device-credential authentication over Windows Hello (auth track) | proposed | [0091-biometric-and-device-credential-via-windows-hello.md](0091-biometric-and-device-credential-via-windows-hello.md) |
| 0092 † | A real fork for translated arm64 code | accepted | [0092-arm64-guest-fork.md](0092-arm64-guest-fork.md) |
| 0092 † | Telephony over a Windows cellular modem | proposed | [0092-telephony-cellular-modem.md](0092-telephony-cellular-modem.md) |
| 0093 † | ptrace between processes | proposed | [0093-cross-process-ptrace.md](0093-cross-process-ptrace.md) |
| 0093 † | Passkeys through Windows' WebAuthn API | proposed | [0093-passkeys-windows-webauthn.md](0093-passkeys-windows-webauthn.md) |
| 0093 † | Wi-Fi connections through user-approved Windows profiles | proposed | [0093-wifi-connections-through-windows-profiles.md](0093-wifi-connections-through-windows-profiles.md) |
| 0094 | SIM state without a cellular modem follows AOSP (UNKNOWN) | accepted | [0094-sim-state-without-a-modem.md](0094-sim-state-without-a-modem.md) |
| 0095 | 360 Jiagu shells without x86 libraries: per-app arm64-v8a ABI presentation | decided by the maintainer | [0095-jiagu-shell-abi-selection.md](0095-jiagu-shell-abi-selection.md) |
| 0096 | Gesher's ELF loader as /system/bin/linker64 | decided by the maintainer | [0096-elf-loader-as-system-linker64.md](0096-elf-loader-as-system-linker64.md) |
| 0097 | POSIX FIFOs as WSL FIFO files with a shared ring per FIFO | proposed | [0097-posix-fifos.md](0097-posix-fifos.md) |
| 0098 † | App Widgets, with Gesher Widgets as the desktop's widget host | accepted | [0098-app-widgets-gesher-widgets-host.md](0098-app-widgets-gesher-widgets-host.md) |
| 0098 † | The ART symbol layer: libart.so for ART-hooking frameworks | accepted | [0098-art-symbol-layer.md](0098-art-symbol-layer.md) |
| 0098 † | Battery optimization exemptions, decided in the Control Center | proposed | [0098-battery-optimization-exemption.md](0098-battery-optimization-exemption.md) |
| 0099 | NFC reader mode over the PC's contactless smart-card reader (PC/SC) | proposed | [0099-nfc-reader-mode-over-pcsc.md](0099-nfc-reader-mode-over-pcsc.md) |
