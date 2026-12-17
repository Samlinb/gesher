# App isolation (AppContainer)

The installed launcher uses the machine protected runtime for ordinary device
commands. Each application runs in its own Windows AppContainer, under a separate
service identity; its private data is under `%ProgramData%/Gesher Protected Android`
with service/package ACLs. The interactive Windows user has no direct access to
isolated packages' private data. Android permission checks and authenticated
Binder admission remain in force. See [the keystore threat model](keystore.md).

The native Binder broker uses the private service identity in Windows session
zero, with Windows' noninteractive service-logon window station and a separate
authority-owned job. Application and system-server windows use the selected
interactive session. The broker's Windows initialization therefore needs no
exit-session grant on the user's `WinSta0`; desktop operations use the WTS
helpers described below. Both jobs are stopped before the private profile is
unloaded.

Setup installs the protected machine runtime through Windows elevation. It
requires an all-users WebView2 Runtime. First import of an existing desktop
profile requires elevation too: the service preserves a private recovery copy,
rewraps known DPAPI records and retires readable originals before app admission.
An outstanding reader, redirected path or ambiguous recovery blocks startup.
The launcher reports a failure if the protected service cannot start.

First initialization also records when no desktop data exists, and binds that
decision to the private data directory's Windows file identity before admitting
applications. Desktop-only metadata created later is not imported over an
established private device. An interrupted empty initialization accepts only its
still-empty protected directory; an ambiguous existing data tree blocks startup.

Standalone APK and DEX execution use the contained supervisor and desktop-user
data, rather than the private installed device. They do not provide the separate
identity protection against same-user Windows malware. Portable distribution
includes the protected-runtime installer; ordinary device commands require that
machine component even when the desktop files are portable.

This is the implementation map for [ADR 0090](decisions/0090-appcontainer-app-isolation.md)
and issues #314 and #783. The historical milestone results below are evidence for
the specific builds named there. They do not qualify the new installed default.
Exact-head CI and installed Windows/ART end-to-end qualification remain required.

## Installed device commands

```powershell
gesher-app start
gesher-app my-app.apk
gesher-app list
gesher-app clear-data com.example.app
gesher-app backup com.example.app C:\Backups\example.zip
```

Clear-data, backup, uninstall and changes to security settings require Windows
elevation. They run under a stopped-installation fence. Clearing data rotates the
private directories and refreshes native storage identities before relaunch;
backup exports only the selected package to the explicitly selected destination.
Interrupted maintenance is recovered before application admission.

Listing accounts still requires Windows elevation. The elevated launcher sends
only a successful account list back to the requesting launcher over a one-use
local pipe. Its DACL retains the requesting Windows user's access and permits
an enabled Builtin Administrators SID only `FILE_WRITE_DATA | SYNCHRONIZE` plus
`FILE_READ_ATTRIBUTES`, which `CreateFileW` adds to every open, to permit the
reply connection when UAC uses another administrator's account.
This adds no access for unrelated ordinary users, AppContainer packages or
capabilities. A filtered administrator's deny-only group cannot grant access.
The administrator ACE grants neither reading nor creating another pipe instance:
[`FILE_GENERIC_WRITE` would also grant `FILE_CREATE_PIPE_INSTANCE`](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights),
so the writer requests only its specific write/wait rights. The reader still
checks the exact launched process ID through its retained process handle and
the exit status. The writer still checks the reader's process ID, creation time
and session and forbids pipe-server impersonation; remote clients remain rejected.
When another administrator cannot open the reader process through its DACL, the
writer temporarily enables its already-assigned `SeDebugPrivilege` on a disposable
clone of its effective token, solely for a `PROCESS_QUERY_LIMITED_INFORMATION |
SYNCHRONIZE` handle to that same-session pipe server (whose PID must match the key).
It restores the exact original thread token, or absence of impersonation, before
checking creation time/liveness or writing data. It never changes the primary
process token or the reader's DACL, never substitutes an unrestricted primary
token for a restricted thread token, and fails closed if the privilege is absent.
A failure to restore the security context terminates the writer. This avoids
adding temporary administrator grants to the reader process's DACL. It changes
only the temporary return channel, not the authority's authorization.
Account removal does not use this channel. The Control Center's internal
`accounts list-encoded` command emits `accounts-empty` for a confirmed empty
list. Missing output is an error. Plain `accounts list` keeps its existing format.

The native routing fixture checks the production pipe's actual Windows DACL,
`AccessCheck` and pipe opens with restricted token clones. Making the current
user SID deny-only isolates the enabled administrator grant; disabling both
SIDs models an unrelated ordinary user, and the standard `RESTRICTED` SID as a
restricting SID exercises the restricted-token access-check pass. AppContainer
denial follows from the DACL holding exactly those two ACEs, with no package or
capability ACE. These are models, not another logged-in account or a real
AppContainer. The fixture's real child processes exercise the
production reply protocol against a reader process DACL that grants only its own
user and SYSTEM, including an administrator-only writer model, missing privilege,
failed privilege/impersonation operations, exact token restoration, failures and
output bounds. Neither fixture runs UAC or supplies another account's
credentials; an installed Windows
test with actual UAC consent remains necessary to qualify that complete flow.

Installed APKs are public read-only code on Android, including resources opened
through an `ApplicationInfo` supplied by another application. Gesher preserves
that operation through file capabilities for authenticated current applications;
package visibility continues to govern metadata discovery. The protected policy
indexes only current base and split APKs, with their installation owners, file
identities and code generations. Updates and removals invalidate old source paths
before publication. The broker opens the indexed archive without
following reparse points, rechecks the current policy before delivery, and transfers
a read-only handle that permits Windows deletion. An already delivered resource
handle can finish reading during an update; it cannot prevent provider replacement
or uninstall. Sensitive `app.metadata` sidecars, app data, compiler output and native
libraries are outside this path. This follows Android 16's
[supplied-ApplicationInfo resource loading](https://android.googlesource.com/platform/frameworks/base/+/android-16.0.0_r4/core/java/android/app/ApplicationPackageManager.java#2178),
[public APK and private metadata modes](https://android.googlesource.com/platform/frameworks/base/+/android-16.0.0_r4/services/core/java/com/android/server/pm/PackageInstallerSession.java#2156)
and [APK read/map policy](https://android.googlesource.com/platform/system/sepolicy/+/android-16.0.0_r4/private/app.te#460).
Widget state records both installations' owner UUIDs. Older state without that
provenance requires the user to bind widgets again; a reused package UID cannot
recover another installation's consent.

### Desktop resources

Camera, audio, document selection and external URL handlers run under the actual
Windows desktop user through closed WTS helpers. Document operations retain the
original selected files and directories, including writable and persistent
DocumentsProvider URIs. The authority redeems actual disk handles; helpers never
receive private application-process or token handles. Desktop locale, region,
certificate and proxy settings are published from that user's identity.
When a delegated file cannot be reopened by the private broker, the authority
inspects its seal metadata and returns only the seal bits. Transferred data
rights are a subset of the original handle's rights, reduced further when seals
prohibit writing. Failed inspection refuses transfer.

Pipe descriptors transferred through Binder, Unix sockets or process startup
carry the original pipe, shared open-file description and synchronization mutex
as explicit handles. A `Local` mutex name alone resolves differently in separate
AppContainers. Import validates the actual mutex and limits its rights to waiting
and releasing; it never recreates a gate from the name. Unix-socket delivery
keeps broker-owned staging until the receiver captures its own handles and
acknowledges, or disconnects, so cancellation cannot strand staging handles or
close handles the receiver has already adopted.

PC storage remains an explicit setting. Its mapped paths pass through the
package's storage policy and a WTS rooted filesystem broker; system, credential
and Gesher-private paths remain blocked. Reparse points and hard-linked PC
entries are refused where their destination cannot be safely bounded. These
unsupported cases report failure instead of selecting or modifying another file.

### Network access

Android `INTERNET` is required for Internet access. LAN and access to services
running on the PC require separate installation-bound grants:

```powershell
gesher-app network-access com.example.app status
gesher-app network-access com.example.app lan-allow
gesher-app network-access com.example.app lan-deny
gesher-app network-access com.example.app localhost-allow
gesher-app network-access com.example.app localhost-deny
```

Changing a grant closes running instances and retires their existing network
authority. Reinstalling requires new approval; signer-authorized upgrades retain
the network grants of the installation. POSIX networking uses
authenticated retained TCP/UDP sockets and bounded DNS workers. Native Windows
networking, including WebView2, is constrained by service-installed per-package
Windows Filtering Platform rules before native network capabilities are granted.
On-link routes and PC addresses are refreshed from Windows notifications; a
failed refresh terminates the installation job. These filters supplement the
Windows firewall and the user's content filter. Desktop proxy settings and
Windows certificate stores are published from the actual desktop identity into
the private runtime; trust-store staging is confined to a writable state child
of the otherwise immutable system view.

### App isolation settings

The Control Center's **Isolation** menu and the desktop commands below apply to
one installed app. Running without isolation asks for confirmation in a
Windows dialog. The app and its child processes then have the full access of
the Windows account. A change closes running instances so the next launch
uses the selected mode. Apps start isolated unless the user authorizes an
exception for the current installation. An updated or reinstalled app needs
a new authorization.

```powershell
gesher-app app-isolation com.example.app
gesher-app app-isolation com.example.app unisolated
gesher-app app-isolation com.example.app isolated
```

The setting applies to installed desktop apps. Standalone APK and DEX
launches and the USB companion use their own isolation paths.

Headless launches can exercise ART and the storage broker. Testing desktop
input or paste requires an interactive Windows session. Testing camera frames
or microphone samples requires an available Windows capture device and the
corresponding Android grant. In the absence of a capture device, applications
see the runtime's unavailable-device path.

### Historical M1 fixtures

- `tests/windows/tracks/53-sandbox.ps1` (CI): binderd in sandbox mode and the
  production launch path with real AppContainer tokens
  (`tests/sandbox/appcontainer-probe.cc`).
- `tests/windows/sandbox/AppContainerPoc.ps1 -Dir <test layout>`: a device with the
  sandbox on installs and launches `lifecycle.apk`, records the app process's
  token and prints the logs. `-NoSandbox` runs the same as a baseline.

The CI probe also holds one AppContainer process open while the broker changes
shared storage from modify to read-only to scoped, and removes own-directory
grants at uninstall. It checks fresh opens of existing and host-created shared
files, denial of other packages' private directories, the package's own
directories, Windows owner cleanup, and readability of successive atomically
replaced policy files. This tests Windows ACLs and the native grant functions;
it does not establish a complete Android app launch in M1.

## Optional native Windows networking in a developer cohost

The closed developer cohost can explicitly enable native Windows network clients
with `GESHER_COHOST_NATIVE_NETWORK=1` before the device starts. The setting is
captured only by the authenticated native system-server bootstrap; changing a
later launcher's environment does not change an existing device. This is a
developer/operator option, not an Android permission or a default for ordinary
single-process, standalone or private-service launches. The default remains off,
so Java-only cohosts do not acquire a WFP/elevation prerequisite.

When enabled, an INTERNET app receives native Windows network capabilities only
in a suspended child whose exact retained process, AppContainer SID, Windows user
and installation job are authenticated by binderd. Binderd commits the same WFP
policy used by the private service before acknowledging admission and before the
launcher resumes that child. Actual custom token capabilities still select
INTERNET, LAN and PC-localhost consent. The setting cannot grant any of them.
The cohost must have Windows permission to manage WFP and loopback exemptions;
a failure rejects native admission with no unrestricted fallback. This option
must not be used to run arbitrary untrusted applications as an elevated user.

Native own-endpoint publication uses that broker's policy instance. Its receive
exception requires the same live installation and active retained job. A stopped
job cannot authorize another generation. Trusted stop/uninstall retires its exact
policy and exemption after independently confirming that every retained job is
empty, even when the current enablement setting is off. A later authenticated
application admission also retires stopped state left by a natural exit, including
an admission with no native capability. The admitted child and its inherited native token remain tied to that job. The
installed private service retains its existing authority and launch path.

The isolated `binder_protected_admission_test --cohost-native-network-only`
fixture exercises actual Windows AppContainer sockets, the authenticated pending
child/job handshake, native policy denial and owned-endpoint delivery, and return
to a default/no-native generation. It does not qualify Chromium's network process
or ART/WebView integration; those remain separate end-to-end gates.

## M1 design

| Process | Token |
|---|---|
| binderd, servicemanager | the user's (broker) |
| system server | the user's (broker: devices, account store, shortcuts, HKCU) |
| app processes | the package's AppContainer |
| `gesher-exec` children of an app | inherit its AppContainer |
| dex2oat, profman | the user's today; a container in M4 |
| Control Center, `gesher-launch`, scripts | the user's |

- **Profile name**: `Gesher.App.` + the first 40 hex digits of SHA-256 of the
  device's canonical data root, a NUL and the package name
  (`CreateAppContainerProfile` allows 64 characters of a restricted set; the root
  keeps two devices of one user apart). Created at the first launch, deleted at uninstall while the switch is
  on. Grants stay when the switch is turned off (see the ADR's consequences).
- **Files** (explicit, inherited ACEs; idempotent, an ACE already present on the
  root is not written or propagated again, so a propagation that stopped part way,
  or a file renamed into the tree with an explicit ACL, is not repaired until M2):

  | Path | Trustee | Access |
  |---|---|---|
  | the runtime's directory, `ANDROID_ROOT`, `ANDROID_ART_ROOT`, `ANDROID_I18N_ROOT`, `ANDROID_TZDATA_ROOT`, the boot class path's directories | capability `gesherRuntimeFiles` | read, execute |
  | the package's code directory (`data/app/<pkg>-n`) | the package's container | read, execute |
  | its CE and DE data directories, its current profile directory | the package's container | modify |
  | its `.logcat` file | the package's container | modify |
  | `TEMP`/`TMP` | the container's own folder (`GetAppContainerFolderPath`) | (owner) |

- **Capabilities**: `gesherRuntimeFiles` and `gesherBinderClient` always;
  INTERNET selects the custom `gesherInternet` broker capability. Explicit LAN
  and PC-localhost consent select `gesherLan` and `gesherHostLoopback`. Native
  Windows capabilities in the optional cohost path above require authenticated
  WFP admission; the custom capabilities alone do not open that native route.
  Devices continue through the system server's services.
- **External storage** (when this experiment is enabled): policy publication
  updates the package's live storage ACEs, including downgrades and revocation.
  Shared grants inherit into newly created files. `Android/data` and
  `Android/obb` have protected DACLs retaining Windows user/SYSTEM access;
  each package receives a separate explicit grant on its own directories.
  Policy files receive their read ACE before atomic replacement so a running
  container can read the replacement inode. ACL errors abort publication and
  are reported, rather than treating a requested permission as applied.
  `MEDIA_RO` uses a coarse read ACL; media-type selection is enforced by the
  storage policy layer, not by Windows ACLs. This remains the optional M1
  experiment, not isolation for arbitrary native code. Existing open Windows
  handles retain the access the kernel already granted, protected/imported
  child ACLs can prevent inheritance, and Windows can skip propagation into
  children held without compatible sharing. The remaining M2 work still applies.
- **binderd** (sandbox on): clients open the pipe for read, `FILE_WRITE_DATA` and
  `FILE_WRITE_ATTRIBUTES` only (`kPipeClientAccess`), and the capability gets just
  that: never `FILE_CREATE_PIPE_INSTANCE`, so a container cannot serve an
  instance of the device's pipe. Pipe DACL `D:P(A;;GA;;;SY)(A;;GA;;;<user>)(A;;0x12018b;;;<gesherBinderClient>)S:(ML;;NW;;;LW)`.
  A restricted client's hello (in an AppContainer, or below Medium integrity,
  which the Low label also admits) is refused (`-EPERM`) when it claims a UID
  below 10000 or a pid other than its own (`GetNamedPipeClientProcessId`). The
  user's own Medium processes (the system server) are admitted as before.

## Milestones

| | Milestone | Status |
|---|---|---|
| M0 | ADR: threat model, trust split | done: ADR 0090 |
| M1 | Proof of concept: launch path, grants, binderd admission, a real launch; collect what is denied | done, results below |
| M2 | Runtime fixes for containers: descriptors, named objects, properties, record locks; caller UID from the container SID | implemented; installed qualification pending |
| M3 | Permission → capability mapping, devices through the broker, network switches, loopback exemption policy | implemented; installed qualification pending |
| M4 | dex2oat, profman and `gesher-exec` in containers; LPAC where no device is needed | compiler admission implemented; installed qualification pending |
| M5 | On by default, per-app opt-out, docs/microg.md's warning updated | installed launcher implemented; qualification pending |

## M1 results (2026-11-23)

Windows Server 2025 (26100), local build of `main` at 0d25937 with this change
(dalvikvm, binderd, servicemanager, gesher-app.jar) over the framework, boot jars
and boot image of a CI layout from 2026-11-21 (the only patch change between them,
#157, does not touch this path). `lifecycle.apk`, headless.

**Works:**

- Profile creation, the grants above (no grant reported an error), and `CreateProcessW` with
  `PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES`: the app process ran as
  `S-1-15-2-…` at Low integrity (0x1000), its stdout and stderr in its log.
- In the container, ART started from the granted runtime files: boot class path,
  ICU, tzdata, `build.prop`, the package's logcat file.
- binderd (probe, CI track): a contained process with `gesherBinderClient` is
  admitted at its own pid with an app UID; its claims of UID 1000 or of another
  pid get `EPERM`; a container without the capability cannot open the pipe
  (`ERROR_ACCESS_DENIED`); the user's own file in `%TEMP%` is closed to it
  (`ERROR_ACCESS_DENIED`). A Low integrity process outside a container gets
  `EPERM` for UID 1000 as well, and the user's Medium process is still admitted
  with UID 1000.
- The same layout without the sandbox (`-NoSandbox`) runs `lifecycle.apk` to
  `onResume` and a clean exit.

**Blocks (M2), in the order the launch met them:**

1. **Descriptors.** gesher-base reserves every fd by opening `NUL`
   (`compat/posix/src/fd.cc`, `ReserveFd`). In an AppContainer `CreateFileW(L"NUL")`
   fails with `ERROR_ACCESS_DENIED` for every access mask and for `\\.\NUL`, so
   `eventfd`, `epoll` and sockets fail with `EACCES`, and the Looper aborts:
   `Could not make wake event fd: Permission denied`. Anonymous pipes,
   unnamed events and `Local\` objects of its own do work in the container, so
   the reservation needs a handle of that kind (or one the broker passes).
2. **System properties.** The area file is under `data/system/gesher-properties`
   and opened read/write by every process (`system_properties.cc`); the container
   has no access there, so the process falls back to its own `build.prop`
   values and cannot set the `ro.*` it seeds. Android's model fits: the area
   read-only to apps, writes through the system server.
3. **Shared named objects.** App processes share `Local\` objects with the
   system server and binderd by name: the descriptor broker's doorbell and
   stream positions (`binder_wire.h`), the properties mutex, the logging mutex,
   process mailboxes, revocable files, open file description pipes (`ofd.cc`),
   native fences (`native_fence.cc`), the audio shared state
   (`compat/media/audio/shared_state.cc`) and the trust store's lock
   (`compat/net/trust_store.cc`). In an AppContainer `Local\` is the
   container's own namespace, so these are silently separate objects. They need
   handles passed by the broker (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`, or the
   rights channel) or objects created in the container's namespace by the broker.
4. **Record locks.** The registry is in `%ProgramData%\Gesher\RecordLocks-v1`
   with `Global\Gesher.RecordLocks.v1` (`record_lock_registry.cc`); the
   container can neither resolve `ProgramData` (`SHGetKnownFolderPath`:
   `E_ACCESSDENIED`) nor open the directory, and a `Global\` mutex it creates is
   not the one other processes use.
5. **Thread queries.** `sched_getscheduler` of the process's own threads fails
   (seen in the abort's thread dump only).

**Not reached yet** (beyond the Looper): binder transactions from an app
process, windows and Direct3D, the JIT and its profile, WebView2, clipboard,
IME and drag and drop under UIPI, Conscrypt and the user's root store
(`CurrentUser\Root`, content filters), loopback.

**Not a security boundary yet:**

- A contained process can still claim another application's UID (≥ 10000) to
  binderd; M2 takes the UID from the container SID.
- With the switch on, the pipe's Low label lets the user's own Low integrity
  processes outside any container use the user's full-access ACE: they cannot
  claim a system UID or another pid, but they could create an instance of the
  device's pipe or change its DACL (a Medium label stops both when the switch is
  off). The DACL cannot tell Low from Medium processes of one user, so M2 replaces
  the named pipe for contained processes with a connection the broker hands each
  one at launch (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`), and keeps the pipe at
  Medium.

## Open questions

- WebView2 under an unpackaged AppContainer parent.
- Whether the JIT needs the `codeGeneration` capability outside the `*FromApp` APIs.
- Clipboard, TSF and drag and drop under UIPI (Low integrity).
- Reading `CurrentUser\Root` from a container, for content filters.
- The cost of propagating ACEs over large data directories.

## Importing saved document grants

Older `com.gesher.documents` URIs beginning with `/` were relative to the
desktop runtime's original Windows drive. A first private import containing
such persisted document/tree grants stops instead of guessing that drive from
the current installation. Run `gesher-app start --legacy-documents-drive D`,
using the actual original drive letter. This requires Windows elevation and
applies only before the first import; it cannot remap an existing private realm.

Empty grant files, unrelated providers and explicit `/mnt/<drive>` document IDs
do not require this option. The authority stores the selected drive in immutable
per-profile state and supplies `GESHER_DOCUMENTS_DRIVE` to the runtime. New
selections use explicit drive IDs. Moving the launcher later does not rewrite
saved URI strings or change their drive.

## Desktop presentation controls

The desktop CLI also passes three explicit presentation controls when starting a
private realm: `GESHER_DISPLAY` (`WIDTHxHEIGHT[@DPI]`, dimensions 1–16384 and
density 1–4096), and the opt-in `GESHER_SURFACE_TRACE_INVALIDATION` and
`GESHER_WINDOW_DEBUG` diagnostics. They apply to the newly started realm and its
applications; stop that profile's device before changing them. The authority
validates a closed display field and two booleans, rather than accepting an
arbitrary caller environment. These controls grant no additional access to
private files or Windows resources.

## Native loopback ownership

The explicit per-app PC localhost grant is bidirectional: while enabled, PC
processes may communicate with that app's owned loopback endpoints. With the
grant off, kernel rules admit only the same private package and its trusted
broker. Endpoint deny rules survive an authority crash; endpoint permits do not.
Rules match the actual Windows account as well as the package SID, using
[`ALE_USER_ID` and the documented endpoint conditions](https://learn.microsoft.com/en-us/windows/win32/fwp/filtering-condition-identifiers-).
Exact numeric filter weights enforce the intended order within Gesher's
sublayer according to [WFP filter arbitration](https://learn.microsoft.com/en-us/windows/win32/fwp/filter-arbitration).
