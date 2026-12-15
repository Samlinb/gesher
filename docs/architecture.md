# Architecture

Gesher runs Android apps as Windows processes. An installed Gesher starts a
small "device" of Windows processes that plays the part of an Android phone.
Each app runs in a process of its own and talks to the device over Binder, as
it does on a phone.

Every process that runs Android code is `dalvikvm.exe`: the Android Runtime
(ART) with AOSP's `framework.jar`, on a thin layer that maps Linux and Android
platform services onto Win32.

## The device

```
Explorer / Start menu / .apk double-click
        │
        ▼
gesher-launch.exe ──► gesher-app.exe ──► dalvikvm  com.gesher.app.Launcher
 (no console window)   (gesher-app.ps1      (the launcher: starts the device if
                        is the fallback)     it does not run, then asks it to
                                             start the app)
                                                   │ starts, detached, once
        ┌──────────────────────────────────────────┘
        ▼
┌──────────────────────────── the device (one per Windows user) ───────────────────────┐
│  binderd.exe          the Binder driver as a process                                 │
│  servicemanager.exe   AOSP's servicemanager, over binderd                            │
│  system server        dalvikvm  com.gesher.server.SystemServer --persistent          │
│                       about 65 services registered in Services.java                  │
│                       starts an app process when a package needs one                 │
│  app process, one per running app (started by the system server)                     │
│                       dalvikvm  android.app.GesherAppProcess --package P             │
│                       app code, framework.jar, ART, HWUI/Skia, its own Win32 windows │
└──────────────────────────────────────────────────────────────────────────────────────┘
```

There is one device per data directory (`$ANDROID_DATA`, found through its
state file and a mutex named after it), which for an installed Gesher is one
per Windows user
([`Device.java`](../app/java/com/gesher/server/Device.java)).

The system server ends the device after `GESHER_IDLE_TIMEOUT` seconds (default
600) with no app in use, or on `gesher-app shutdown`.

### Who starts whom

1. `gesher-launch.exe` is what Explorer starts for an app shortcut, an `.apk`
   or a toast click. It runs `gesher-app.exe`, or `gesher-app.ps1` if the
   executable is not installed
   ([`gesher_launch.cc`](../compat/shell/gesher_launch.cc),
   [`gesher_app.cc`](../compat/shell/gesher_app.cc),
   [`gesher-app.ps1`](../tools/package/gesher-app.ps1)).
2. `gesher-app` runs `dalvikvm` with `com.gesher.app.Launcher`
   ([`Launcher.java`](../app/java/com/gesher/app/Launcher.java)).
3. The launcher finds the device through its state file, under a mutex. If the
   device is not running, the launcher starts `binderd.exe`, waits for its
   pipe, starts `servicemanager.exe`, then starts the system server with
   `--persistent --adopt <binderd>,<servicemanager>`. All three are detached;
   the system server puts itself, binderd and servicemanager (`--adopt`) and
   every app process it starts in its kill-on-close job, so they all end when
   it ends.
4. The system server publishes its services with servicemanager
   ([`SystemServer.java`](../app/java/com/gesher/server/SystemServer.java)).
5. When an activity, service, broadcast or provider needs a package with no
   process, the system server starts a new `dalvikvm` running
   `android.app.GesherAppProcess`
   ([`Zygote.java`](../app/java/com/gesher/server/Zygote.java),
   [`ActivityTaskManagerService.java`](../app/java/com/gesher/server/ActivityTaskManagerService.java)).
   Windows has no fork, so there is no zygote to fork from: each app process
   is a fresh VM. (Gesher does implement a real fork for translated arm64
   native code inside an app, [ADR 0092](decisions/0092-arm64-guest-fork.md);
   that is not how app processes start.)
6. The app process attaches to the system server
   (`ActivityThread.attach` → `attachApplication`), and the server drives it
   with the framework's own client transactions.

The app process draws its own windows: each top-level Win32 window is created
by the app's process, not by the system server
([`GesherAppProcess.java`](../app/java/android/app/GesherAppProcess.java),
[graphics](graphics.md)).

### How an app call reaches a service

```
app code ─► android.content.pm.IPackageManager.Stub.Proxy      (framework.jar)
         ─► /dev/binder in gesher-base ─► named pipe ─► binderd
         ─► system server, Binder thread
         ─► com.gesher.server.stub.IPackageManagerStub          (generated)
         ─► StandIn proxy ─► PackageManagerService
         ─► Windows* class ─► native method ─► compat/*
```

- `IFooStub` is a concrete `IFoo.Stub` that
  [`app/gen/StubGen.java`](../app/gen/StubGen.java) writes at build time for
  each interface listed in [`app/build.sh`](../app/build.sh). Its generated
  `onTransact` unmarshals the call and delegates it.
- [`StandIn`](../app/java/com/gesher/server/StandIn.java) is a `Proxy` over the
  interface. It dispatches to a subclass of `IFoo.Default` that overrides only
  what Gesher implements. A method it does not override is logged once and gets
  `Default`'s answer, or throws in strict mode (`--strict-services`).
- Services that need Windows call a `Windows*` class, for example
  `WindowsPrint` or `WindowsHello`. Its `native` methods are registered by the
  matching file under [`compat/`](../compat), for example
  [`compat/print/print_jni.cc`](../compat/print/print_jni.cc).
- A service whose interface has no generated stub is a plain `Binder` with the
  proxy as its local interface. It serves its own process only.
- A few services are served in each app's own process, in both modes, not by
  the system server: `media.camera`, accessibility and the proxy settings
  (`installInProcess` in
  [`GesherAppProcess.java`](../app/java/android/app/GesherAppProcess.java)).
- [`binderd.cc`](../compat/binder/binderd.cc) keeps what the Linux driver keeps:
  processes, threads, nodes, references, transactions and death notices. File
  descriptors travel as Windows handles.

See [Binder and system services](services.md) for the piece-by-piece table and
the architecture decisions it links.

### Single-process mode

A second mode runs one app alone, with no device
(`gesher-app my.apk --single-process`, entry
[`Main.java`](../app/java/com/gesher/app/Main.java)).

- There is no binderd, servicemanager or system server.
- `Services.createInProcess` builds the same stand-in services, and
  `Services.installInProcess` serves them in the app's own process. A stand-in
  servicemanager replaces `ServiceManager.sServiceManager`, because without a
  driver `BinderInternal.getContextObject()` has none to return.
- Calls are direct: `IFoo.Stub.asInterface` returns the stub itself, with no
  Parcel round trip.

`--system-server` is a third form: a device for this run only, with the app
attached in the calling process ([`gesher-app.ps1`](../tools/package/gesher-app.ps1)
and [`gesher_app.cc`](../compat/shell/gesher_app.cc)).

| | Device (default) | `--single-process` |
|---|---|---|
| Processes | binderd, servicemanager, system server, one per app | the app alone |
| Service calls | Binder over binderd | direct Java calls |
| Shared between apps | services, installed packages, accounts, notifications | nothing |
| Lifetime | until `shutdown` or idle timeout | until the app ends |
| Started by | `gesher-app launch`, shortcuts, `.apk` | `gesher-app my.apk --single-process` |

## Inside an app process

```
┌──────────────────────── dalvikvm (one per running app) ───────────────────────────┐
│  app code: classes.dex                    app native code: lib*.so                │
│ ─────────────────────────────────────    ───────────────────────────────────────  │
│  framework.jar  (AOSP, unmodified where   ELF loader ─ bionic-on-Win32            │
│  possible), calling system services       └ arm64 → x86-64 translator             │
│  over Binder                                                                      │
│ ─────────────────────────────────────                                             │
│  libcore (java.*) + Conscrypt (TLS)  ──► Windows cert store                       │
│  ART runtime  (AOSP, ported)                                                      │
│  libandroid_runtime, HWUI, Skia  ──► OpenGL ES ──► ANGLE ──► Direct3D 11          │
│ ───────────────────────────────────────────────────────────────────────────────── │
│  gesher-base: the Linux-isms ART and friends need, on Win32                       │
│   mmap/mprotect → VirtualAlloc/MapViewOfFile   futex → WaitOnAddress              │
│   SIGSEGV → vectored exception handlers         /proc → synthesized               │
└───────────────────────────────────────────────────────────────────────────────────┘
```

## Components

### 1. APK loader
Opens the `.apk` (a zip), parses the binary `AndroidManifest.xml` and
`resources.arsc`, picks the right native-library ABI, and prepares a per-app
data directory, `$ANDROID_DATA/data/<package>` (see
[app data storage](app-data-storage.md)). Registered as the
handler for `.apk` files.

### 2. ART
The Android Runtime from AOSP. ART already builds and runs on Linux hosts (for
tests and host tools); Gesher adds a Windows host target. Main porting points,
each validated by [`probes/platform`](../probes/platform/platform_probe.c):

| ART needs | Linux mechanism | Windows equivalent |
|---|---|---|
| implicit null checks | `SIGSEGV` handler rewrites PC | vectored exception handler rewrites `Rip` |
| stack overflow checks | guard page + `SIGSEGV` | guard page + `SetThreadStackGuarantee` |
| locks, monitors | `futex` | `WaitOnAddress` / `WakeByAddress*` |
| compressed references | heap below 4 GiB via `mmap` hint | `VirtualAlloc` at chosen low address |
| boot image, `.oat` files | `mmap` of file at fixed address | `MapViewOfFileEx` |
| JIT code cache | `mprotect` RW↔RX, dual mapping | `VirtualProtect`, `MapViewOfFile3` |

The scale of the remaining work is tracked by the
[AOSP survey](../.github/workflows/aosp-survey.yml), which counts every
Linux-specific API use in the projects we port.

### 3. Framework and system services
Gesher runs the real `framework.jar`. On a phone an app talks to
`system_server` over Binder. Gesher keeps that shape: the system server is
`com.gesher.server.SystemServer`, and its services are Java re-implementations
(`Services.java`) served behind generated Binder stubs, as
[described above](#how-an-app-call-reaches-a-service). In single-process mode
the same services run inside the app, the approach Robolectric uses to run the
framework on a JVM. Only the services an app actually touches are implemented,
and an unimplemented method is logged so it can be prioritised.

### 4. Graphics
HWUI and Skia render through OpenGL ES. On Windows, OpenGL ES is provided by
[ANGLE](https://chromium.googlesource.com/angle/angle) over Direct3D 11, the
same stack Chrome uses. Games that use GLES or Vulkan directly reach the same
backends.

### 5. Native libraries
Many apps ship `.so` files. Gesher loads ELF shared objects itself and links
them against a Windows implementation of bionic (Android's libc). x86-64
libraries run directly; arm64-only apps run through dynamic binary translation
with dynarmic, the guest sharing the host's address space
([ADR 0047](decisions/0047-arm64-translation.md)).

### 6. Windows integration
Each Activity task becomes a top-level window. Mouse and pen become touch
events, the keyboard and Windows IME (including Hebrew and RTL) feed Android's
input method, and clipboard, file pickers (Storage Access Framework),
notifications (Windows toasts), audio (WASAPI) and media codecs (Media
Foundation) are bridged. `WebView` is implemented on top of Microsoft Edge
WebView2, which ships with Windows 10 and 11.

## Networking and certificates
Android apps trust only system certificate authorities by default. Gesher
defines the system store as Windows' own trusted roots, so anything the user's
network requires (content filters, corporate TLS inspection) works with no
extra setup.

## What Gesher does not do
- Provide an app store or Google Play.
- Ship Google's proprietary apps or Play Services. microG may be integrated
  later for apps that depend on Play Services APIs.
- Run apps that need kernel drivers or root.

## Desktop script responsibilities

All desktop scripts remain in `tools/package` and are installed by `gesher.iss`.

| File | Responsibility |
| --- | --- |
| `gesher-control-panel.ps1` | Composition: bootstrap, shared state, window creation, event wiring and close policy. It dot-sources the `gesher-panel-<module>.ps1` modules below where their code runs. |
| `gesher-panel-<module>.ps1` | One Control Center responsibility each: `private-desktop`, `logs`, `preferences`, `proxy`, `runtime`, `metadata`, `apps`, `refresh`, `access`, `requests`, `dialogs`, `updates`, `camera`, `storage`, `accounts`, `background-actions`, `install`, `app-actions`, `support`, `navigation`, `status`, `recents`, `device-settings`. They share the panel's script scope. |
| `gesher-panel-view.ps1`, `gesher-panel-{dashboard,appinfo,confirm,message}.xaml` | Window construction, literal localized resources and layout; no operations or event ownership. The loader merges `gesher-panel-theme.xaml` into every window and replaces each `<page:Include Page="name"/>` of a view with `gesher-panel-page-<name>.xaml` before parsing, so a window keeps one element tree and one name scope. |
| `gesher-panel-theme.xaml` | The shared brushes (named by Material role), styles and control templates of every Control Center window. |
| `gesher-panel-page-<name>.xaml` | One Control Center screen each (home, settings, device, apps, allapps, notifications, battery, storage, bluetooth, google, store, camera, updates, about, recents). |
| `gesher-android-{host,appinfo,appdata}.ps1`, `gesher-app-context-menu.ps1` | The Android shell's host status readers, App Info page and its data, and the app context menu. |
| `gesher-panel-actions.ps1` | APK error propagation and background execution, including ConsoleHost/native handle ownership. |
| `gesher-panel-native.ps1` | Native desktop and metadata monitoring helpers. |
| `gesher-app.ps1` | Application/device command entry point and runtime/profile orchestration. |
| `gesher-app-microg.ps1` | microG staging and enable/disable operations. |
| `gesher-update.ps1` | Release discovery, verified download and installer process helpers. |
| `gesher-runtime-files.ps1` | Runtime-owned file synchronization into the Android profile. |
| `gesher-ui.ps1`, `ui-messages.json` | Language selection and message catalog. |
| `gesher.iss` | Per-user installation, shell integration and optional components. |

The panel dot-sources the action module at the former definition site, supplying
`$here` (installed script directory) and the selected UI language.
`New-PanelActionWorker(operation, request)` returns the existing
`PowerShell`, `Handle`, `Disposed` record; its result contains `Errors`. The panel
owns admission, polling, disposal and feedback. Workers receive data, never WPF
controls, retaining helper ordering, exit codes and temporary-file cleanup.
The worker also carries a `Cancel` event. The owner assigns each helper host to
a job of its own before the host runs (it is created suspended until then), and
setting `Cancel` ends every process in that job. The private device service
watches its caller, so it ends the device start or operator it was running for
that caller, as it does when the user closes `gesher-launch`'s progress window.
If Windows refuses the job, the operation still runs and a stop ends only its
host. Work the service, Android's system server or an elevated helper had
already begun may still complete.

After a stop the owner reconciles desktop entries, under a time limit, and only
while `gesher-app status` reports a running device; it reads the state again
before each `list` or `sync-shortcuts`, which would start a stopped device.
After a stopped install it removes the public shell's sync receipt, so the next
`gesher-app start` (the Control Center's Start) synchronizes every package; on a
running device it also runs `sync-shortcuts` now and once more a few seconds
later. After a stopped uninstall on a running device it reads the device's list
for a few seconds and removes that package's desktop entry once the package is
gone; the entry stays while the package is still listed. Errors in a stopped
operation or its reconciliation are not shown: the refreshed dashboard shows
the resulting state. A stopped microG change leaves the device stopped; its
staged files replace the active ones only after every download and verification
succeeded.

Closing the window while an operation runs asks whether to stop it (Enter keeps
waiting). If the user confirms, no new operation starts and the window closes
once the worker and its reconciliation have finished, which can take up to
about a minute. If not, the operation and the window both continue.

Update orchestration stays with confirmation/rendering in the panel; transport
and installer helpers already live in `gesher-update.ps1`. Further splitting
should follow responsibility rather than line counts.
See [Build and package](build-and-package.md) for derived artifacts and validation.

## Native presentation boundaries

Credential dialog `*CreateControls` helpers build controls and fonts on the same
modal thread after state installation. Callbacks retain population, foreground,
focus, cancellation, owner-process checks, result mapping and disposal. The
existing `host_dialog_theme.h` remains the shared C/C++ presentation layer;
no second theme or runtime is introduced. `PaintSplash` owns GDI painting;
launcher process discovery, timeouts and cancellation remain in the launcher.

`window_frame.h` owns initial frame construction, DPI-aware client-to-frame
geometry, Back bar bounds/drawing and non-client geometry/hit testing. It has no
Android events or HWND/COM lifetime ownership. `gesher_window.cc` retains window
creation on its STA, splash discovery/position application, popup/owner policy,
readiness, input, Back state and Android key delivery, close events and rendering.
Windows still provides the standard caption buttons. Shared frame geometry now
serves both client resizing and minimum track size.
See [presentation separation](ui-presentation-separation.md) for validation limits.
