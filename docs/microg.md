# Optional microG runtime integration

Gesher can load the unmodified official microG Services, Companion and Services
Framework Proxy APKs as optional system addons. The integration includes real
authenticator delegation, protected account storage, runtime permissions and
checks on application Binder callers. It remains an experimental, single-user
Windows runtime. Installed device commands use per-package Windows AppContainers
and the separate service-owned private runtime described in [sandbox.md](sandbox.md).
An explicitly unisolated application has the desktop user's full access;
standalone desktop-identity execution does not provide protection from same-user
Windows malware. Installed-runtime qualification limits are recorded there.

Single-process stand-in services keep account changes in memory for that
process. They neither open nor migrate the device's protected or legacy account
records. Persistent account storage remains restricted to the system server.

The initial integration passed 36 offline/integration checks and real FCM delivery
to a terminated client, including after microG crashed and automatically
reconnected. Later trials established manual Google-account sign-in, real Gmail
use, an original Play Store catalog/download/installation and a user-confirmed
Gemini chat. These are measured application trials, not a complete Self-Check or
Google Play Services compatibility claim. See the [initial measured evidence](research/microg-windows-experiment-2026-11-05.md#expanded-protected-runtime-validation),
the [initial validation record](research/microg-integration-validation-2026-11-05.json)
and the [Play/Gemini validation record](research/microg-play-gemini-validation-2026-11-06.json).
The [final qualification](research/microg-final-validation-2026-11-06.json)
records 70 combined checks, the legacy removal adapter, Hebrew/English UI,
atomic split-icon publication and real algorithmic-darkening rendering on
the matching final runtime. At the user's request, all real local app/account
profiles were reset after the historical trials; their APK installation files
were retained for manual reinstallation. No new Google sign-in was performed.

## Install, enable and remove

Use the matching native runtime, with the existing `GESHER_UID` and
`GESHER_BINDER_UID` identity hooks, `libgesher_account_crypto.so` and the matching
`libgesher_webview_bridge.so`.
Updating only `gesher-app.jar` in an older runtime is insufficient. The runtime
includes AOSP's real `com.android.location.provider`
shared library and declaration, the privileged-permission allowlist and the setup
helper. It does not bundle the microG APKs.

Obtain the official APKs and keep them unmodified. Stop the device before
replacing or removing addon files:

```powershell
gesher-app shutdown
# Automatic 1-click download and staging (or select the checkbox in the Windows Installer or Gesher Control Center):
& "$env:LOCALAPPDATA/Programs/Gesher/gesher-app-microg.ps1" -AutoDownload -InstallStore

# Or specify downloaded official APK files manually:
& "$env:LOCALAPPDATA/Programs/Gesher/gesher-app-microg.ps1" `
    -GmsCoreApk 'C:/path/to/com.google.android.gms.apk' `
    -CompanionApk 'C:/path/to/com.android.vending.apk' `
    -GsfProxyApk 'C:/path/to/com.google.android.gsf.apk'
gesher-app start
```

`-GmsCoreApk` is required when enabling; `-CompanionApk` and `-GsfProxyApk` are
optional. These are real APK slots, including a real Companion instead of a
synthetic package-presence check. Companion installation does not supply the
proprietary Play Store, billing or DRM implementations.

The helper verifies the expected manifest package, signed APK contents and
official signer offline before replacing any supplied slot. It stages files as
`system/priv-app/<package>/base.apk` under the selected profile and writes
`microg.enabled`. Startup verifies the fixed slots again before parsing/loading
their application code. In standalone mode an unexpected or modified APK stops startup. As the
package manager does for a system package, startup then keeps each addon's native
libraries for its best ABI in `system/priv-app/<package>/lib/<isa>` (its
`nativeLibraryDir`, with `primaryCpuAbi`), so other processes that load its code,
such as Dynamite modules (`cronet_dynamite`), find them on disk. Libraries already
identical to the verified APK's are not rewritten, changed ones are restored and
any other file or link there is removed. If that directory cannot be prepared (for
example, it is a link, or a stale entry cannot be removed), startup logs it and
does not use that directory: the addon then runs without its native libraries
(Dynamite modules fail to load) until a later startup prepares them. `-Remove`
deletes these extracted libraries too.

The installed protected runtime reads the marker and the three fixed slots
as the desktop user on each persistent boot. The service copies only bounded,
regular, single-link APKs into private staging. The system server verifies the
copies in fresh private package code directories before activating them.
It prepares their native libraries there, leaving the system image read-only.
An invalid staged addon is rejected and logged. Without a verified, selected
GmsCore the private server leaves the integration off. It ignores desktop
environment overrides and does not import permission grants from the staging
directory. While running, Control Center reads the server's actual addon state.
While stopped it shows the configuration for the next boot.

The standalone launcher uses `%LOCALAPPDATA%/Gesher` and enables
`GESHER_MICROG_SPOOF=1` when that profile's marker exists. An explicit environment
value, including `0`, takes precedence. The helper's `-ProfileRoot` and
`-RuntimeDir` support an isolated test harness; the harness must launch the same
profile. They do not change the normal launcher's profile selection.

Open microG Settings to configure Google device registration, Cloud Messaging
and accounts. Staging the APKs does not enable those settings, and the helper
does not write microG's preferences. On device startup,
Gesher sends verified Services `BOOT_COMPLETED` so microG can restore services
enabled in its own settings. Gesher must be running to receive push.

Disable loading on the next device start while retaining APKs and data:

```powershell
gesher-app shutdown
& "$env:LOCALAPPDATA/Programs/Gesher/gesher-app-microg.ps1" -Disable
gesher-app start
```

To remove the three addon APK slots instead, stop the device and run the helper
with `-Remove`. Both operations retain application and account data; neither is
an account-data wipe. Clear any explicit `GESHER_MICROG_SPOOF` override before
relying on the marker's disabled state. Without an installed real GMS package,
Gesher reports no Play services or Play Store package, no Google account and no
token or push registration, as an Android device without them does (#335):
client libraries see `SERVICE_MISSING`, `AccountManager.getAccountsByType`
returns no `com.google` account and `getAuthToken` fails with
`AuthenticatorException`. Sync settings apps stored for the Google account
earlier versions reported (`user@gesher.local`) are removed at start.

## APK verification and certificate compatibility

Only `com.google.android.gms` and `com.android.vending` can receive Google's
compatibility certificate. The feature must be enabled, the APK must request
`android.permission.FAKE_PACKAGE_SIGNATURE`, and official Android `apksig`
verification must validate its complete signed contents and pinned current
microG signer:

```text
9bd06727e62796c0130eb6dab39b73157451582cbd138e86c468acc395d14165
```

Services and Companion require a verified v2/v3 signing scheme. The historical
GsfProxy v0.1.0 is v1-only: the loader accepts only the verified official signer
and this exact artifact SHA-256:

```text
86891b174301f06a1c84187b545a0a2a57044c6b768f3e84e865908743349692
```

This exception does not authorize other v1 APKs, and GSF receives no substituted
Google certificate. Manifest fake-signature metadata cannot select a
certificate or authorize substitution. `GET_SIGNATURES`,
`GET_SIGNING_CERTIFICATES` and package enumeration use the same gate. Permission
ownership and stored capabilities use verified installed code identity rather
than the substituted compatibility certificate.

Ordinary APK installation verifies claimed signatures and split signers,
rechecks copied code, and enforces verified signing continuity on updates.
Unsigned developer fixtures remain supported; replacing their code invalidates
old code-bound capabilities. Loaded APK files must remain unchanged. The
installer prevents installing an application as the reserved `android` owner.

Later certificate-compatibility policy checks reuse the full verification owned
by that exact `ApkPackage` generation. They still require the official current
signer and the allowed signing scheme; v1 additionally requires the complete GSF
artifact hash above. A replacement object verifies its own contents, even at the
same path, size and modification time. Addon admission and override selection
still independently verify the current file's actual manifest name and complete
signed contents: cached object identity cannot replace that boundary. The
standalone packaging verifier and the bundled addon's explicit check before
`PackageParser2` also remain. No result is transferred from a path-based
preflight into a later parsed object.

This removes a conditional duplicate present since the November 5 microG
integration: the first certificate-compatibility check used to reopen an APK
whose parsed object had already fully verified it. It is separate from the
November 19 addition of full verification to ordinary UID boot admission, which
remains mandatory. `tools/test_microg_identity.py` exercises actual official
Companion and exact-pinned GSF APKs, tampered contents, a new generation at the
same path and a valid v1 signature with a changed ZIP comment that must fail the
whole-file pin. It also counts digest input through production verification:
after Companion's full verification, the additional policy check hashes its
753-byte certificate instead of reopening the 4,210,169-byte APK. The test uses
constructed Android manifest objects on the host; `MicrogTest` retains ART
parser coverage. These are operation counts, not Windows startup timings.

## Permissions and application identity

With `GESHER_MICROG_SPOOF=1`, each package receives a durable distinct Android
UID. The registry persists across device restarts and does not recycle allocated
identities. Binder attachment binds the expected process start, PID and UID to
its package; services authenticate this mapping instead of trusting a claimed
package string. Unknown, stale and mismatched callers fail closed. This policy
remains enabled even if GmsCore is absent or removed.

Permission metadata comes from framework resources and installed manifests.
Normal permissions require a declaration, dangerous permissions start denied,
and signature/privileged permissions require verified ownership or the explicit
verified-addon allowlist. A runtime permission request uses the host's
default-deny confirmation dialog and returns the framework grant result.
Unavailable confirmation denies the request. Cache invalidation reaches existing
app processes, so grants and revocations do not require restarting the client.

### Restricted and background permissions

Hard-restricted permissions (`ACCESS_BACKGROUND_LOCATION`, the SMS and call-log
groups, `PROCESS_OUTGOING_CALLS`, ...) can be granted only with a restriction
exemption, as on Android 16 (issue #485). Gesher records the same exemptions as
AOSP:

- **Installer exemption** (`FLAG_PERMISSION_RESTRICTION_INSTALLER_EXEMPT`). Like
  `PackageInstaller.SessionParams` and `pm install`, every Gesher install path
  defaults to `INSTALL_ALL_WHITELIST_RESTRICTED_PERMISSIONS`. A session that
  calls `setWhitelistedRestrictedPermissions(set)` allowlists exactly that set
  (an empty set keeps every restricted permission restricted, like
  `--restrict-permissions`); an update adds to existing exemptions and never
  removes one.
- **System exemption** (`FLAG_PERMISSION_RESTRICTION_SYSTEM_EXEMPT`) for verified
  system addons such as microG, from `ApkPackage.isSystemAddon()`, not from a
  package name.
- **One-time migration.** Packages admitted before this change were installed
  through paths that now default to the installer allowlist. The first boot with
  a runtime-permission ledger lacking `restriction-exemptions=1` adds the
  installer exemption to their requested restricted permissions and clears
  `APPLY_RESTRICTION` there, as AOSP `restorePermissionState` does for exempt
  permissions. Grants, denials, `USER_SET` and `USER_FIXED` are unchanged. Only
  this migration supplies a default exemption at boot: afterwards a restricted
  permission with no recorded state (a permission new to the catalogue, or an
  install whose ledger write was lost) stays restricted. Installs write the
  ledger before reporting success, so an opt-out session never becomes exempt.

An exemption only makes the permission requestable; it never grants it, and the
user consents to every grant through the dialogs below. Legacy apps (target SDK
below 23) are the case where Android grants without a request: AOSP gives an
exempt legacy app its restricted permissions with `REVIEW_REQUIRED` and makes
the user review the app's permissions before it runs (its
`PermissionPolicyService` leaves their AppOps untouched meanwhile). Gesher keeps
those legacy grants (`checkPermission` reports them, as on Android) but has no
such review screen, so it withholds their AppOps as the stand-in for that review
gate, whatever the exemptions (also after the migration): the framework
soft-denies the access,
for example an empty call log. Its unrestricted permissions keep their legacy
grants and AppOps as before.
`PackageManager.get/add/removeWhitelistedRestrictedPermission`
(`IPermissionManager` allowlist calls) follow AOSP: the system allowlist needs
`WHITELIST_RESTRICTED_PERMISSIONS`, the installer and upgrade allowlists also
accept the installer of record, only a privileged caller may add to the upgrade
allowlist, and immutably restricted permissions (storage) need the privilege.

Background permissions follow Android 16's `BackgroundGrantBehavior`: the
foreground "Allow" never grants background access. For targets R and newer,
foreground and background requested together are denied without UI, and a
background request after a foreground grant opens the background choice (Settings
on a phone). For older targets (microG targets 29) the foreground dialog comes
first, then the background choice. A background request without its foreground
is denied without UI. The background choice is a separate native Windows dialog
with, in Android's order, **Allow all the time**, **Allow only while using the
app** (the default) and **Don't allow, not even while using the app**, which
removes all of that access, foreground included, and stops the app if it held it.

The choice follows the rules of the screen Android shows at that point:

- **Request dialog of an older target** (PermissionController's upgrade dialog).
  Each half keeps its own decision history: a repeated refusal sets
  `USER_FIXED`, and a fixed choice is not asked again. Closing the dialog is not
  a decision.
- **Settings page** (App info, below, and the target R+ request, which Android
  sends to Settings). "Allow only while using the app" leaves the ungranted
  background permission as it is, except that one the user fixed is revoked
  again with `USER_SET` only, clearing `USER_FIXED`; "Don't allow" revokes the
  same way (AOSP `AppPermissionViewModel`). A background permission
  the user fixed is still offered there; one that is policy or system fixed is
  not. For the target R+ request, returning without a choice counts against the
  app as in AOSP `sendDirectlyToSettings`: the first time sets `USER_SET`, the
  next `USER_FIXED`, after which the app's requests are denied without UI. A
  dialog that could not be shown is not counted.

When an app opens its own `ACTION_APPLICATION_DETAILS_SETTINGS` while one of its
background permissions is ungranted, changeable on the Settings page and its
foreground is granted, Gesher shows that background dialog instead of the
Control Center and delivers the activity result (`RESULT_CANCELED`, as Settings
does) after the user's choice. microG's `AskPermissionActivity` uses this path
after its first request, so its location service no longer reopens the Control
Center in a loop, even after the user refused twice in the request dialog. Other
App info requests open the Control Center as before.

The trusted host can grant or revoke a requested dangerous permission for user 0:

```text
com.gesher.server.RuntimeCommands pm grant PACKAGE android.permission.POST_NOTIFICATIONS
com.gesher.server.RuntimeCommands pm revoke PACKAGE android.permission.POST_NOTIFICATIONS
```

These are host-runtime commands, invoked with the running device's Binder
namespace, Android environment and boot class path; they are not `gesher-app`
launcher subcommands. `RuntimeCommands` connects as the authenticated host shell.
An application cannot grant itself permissions through the corresponding Binder
API.

Activity/service access enforces caller attribution, exported components and
declared permissions. Protected broadcasts and cross-app FCM delivery enforce
sender authorization. Providers enforce authority ownership and access
permissions. Explicit URI read/write grants support exact/prefix scope and
revocation for the device lifetime; they are bound to installed owner and target
code. Location access requires the authenticated caller and a current runtime
grant, including when delivering updates.

Job scheduling and enqueue authenticate the caller as the declared
`BIND_JOB_SERVICE` service's owner. Namespaces scope that owner's jobs; they do
not select another package. Cancellation and queries stay package-scoped, while
global administration and `scheduleAsPackage` require the host. Unknown remote
callers fail closed. Job callbacks and persisted records check installed UID/code
identity, including when a pending service connection finally delivers job
parameters after an APK update.

Content observers use the provider's access gate at registration and delivery:
the provider owner, an exported provider's read/write/path permission, or any
active URI grant from that provider (including write-only access). Observation
does not grant read or write access to additional content. Each delivery rechecks
the current package identity and provider/grant access, including revocation
between callbacks. Apps targeting below API 26 may observe an authority before
its provider exists; a present provider's refusal is still enforced.
`notifyChange` validates caller attribution and write access for the entire URI
batch before dispatch. Network-sync notifications retain the original notifier's
identity and account visibility when deferred, rather than inheriting the
server's authority. Reading sync settings requires `READ_SYNC_SETTINGS`, and
changing account or global sync settings requires `WRITE_SYNC_SETTINGS`.

## Accounts and credentials

Accounts belong to the installed authenticator's package and code identity.
Only that owner or the trusted host can read passwords/user data or mutate
protected account secrets. Enumeration respects per-client visibility;
visibility alone does not grant a normal authentication token.

Visibility resolves as Android's `resolveAccountVisibility`: the authenticator
always sees its accounts, and a value stored for a client's package and code
identity wins. A client with no stored value gets the authenticator's
`PACKAGE_NAME_KEY_LEGACY_VISIBLE` value (default `USER_MANAGED_VISIBLE`) when
it shares the authenticator's signing certificate, holds
`GET_ACCOUNTS_PRIVILEGED`, targets below API 26 with `GET_ACCOUNTS`, or holds
`READ_CONTACTS` for a type whose authenticator holds `WRITE_CONTACTS`.
Otherwise it gets the `PACKAGE_NAME_KEY_LEGACY_NOT_VISIBLE` value (default
`USER_MANAGED_NOT_VISIBLE`), so an unset client sees nothing in ordinary
enumeration unless the authenticator changed that default. As on Android,
`getAccountsByTypeForPackage` called by the type's authenticator also returns
accounts that are `USER_MANAGED_NOT_VISIBLE` to the client, but never explicit
denials. microG's account provider (`com.google.android.gms.auth.accounts`)
uses this call to list the accounts it may offer a calling app.

Token requests bind the real declared authenticator service and retain the
authenticated requesting application's identity. Normal token access requires
an explicit client/token-type grant; interactive access uses host credential
consent. Authorization is checked before using the cache or calling the
authenticator, and rechecked when the result returns. Custom-token caches are
scoped to client code identity and authenticator-provided expiry. Interactive
authenticator continuations are validated. Add/update session APIs return
opaque, expiring, single-use handles bound to the requesting client and current
authenticator; private session bundles stay inside the server.

Passwords, user data, normal tokens and their grants persist in
`data/system/accounts.sealed`, protected with Windows user-scoped DPAPI and
transactional replacement. There is no plaintext fallback if the native bridge,
decryption or a write fails. Legacy unowned plaintext records are sealed for
recovery and require accounts to be re-added before access; the runtime does not
assign them to whichever authenticator happens to be installed later.

These account paths have been exercised with test authenticators and fake
credentials. They do not validate microG's embedded Google login flow or the
safety of entering a personal Google password into this runtime.

Authenticator discovery accepts enabled private services and enabled exported
services protected by `BIND_ACCOUNT_AUTHENTICATOR`; the Google-type signer gate
still applies. A follow-up regression against the unmodified official APK found
that requiring this permission on private services excluded microG's actual
GoogleLoginService. The correction passed the expanded 37-check offline suite,
including disabled services/apps, unsafe exports and forged Google owners.
See the [authenticator validation record](research/microg-authenticator-validation-2026-11-05.json).

Manual account registration and real Gmail mailbox access have succeeded on the
recorded experimental Windows runtime. The original Google-signed Gmail APK
displayed the existing microG account and loaded its mailbox in a fresh Gmail
profile; no existing mail/app data was imported and no individual message was
opened. This validates that client path on the recorded local tuple. The native
binary reuses a broader cached baseline, rather than a clean build of only this
PR's sources. Two host completion bugs have been corrected: HTTP(S)
JavaScript-interface callbacks now use a
serialized worker while WebView2 remains free to retrieve real login cookies,
and same-document fragment navigation delivers Android's `onPageFinished`
callback (used for completion URLs such as `#close`). The Java jar and its
shared WebView bridge must be updated together. The new bridge preserves browser
CSP/synchronous-XHR restrictions and fails honestly when the page blocks it.

`tests/apps/googleaccount` provides a separate manual client. Its first button
uses the real authenticator through AccountManager; its second requests the
basic email scope and verifies the resulting token with Google's fixed HTTPS
userinfo endpoint. Success requires HTTP 200, an account ID and the selected
account's email. It initiates neither authentication nor network requests on
launch and never logs or stores tokens. This validates that client/scope only,
not every application's Google Sign-In SDK, billing or Play Integrity. Google
may reject an unregistered developer client's scope request.

The manual client must be genuinely developer-signed: Google client identity
includes a certificate digest. Its build now retains a unique local signing key
and verifies the APK before publishing the final output. The first unsigned
manual client registered an account but received Google's `BAD_REQUEST` during
token issuance. See the [signed-client follow-up](research/microg-signed-client-validation-2026-11-05.json).
Signing supplies the missing identity field; it does not itself establish that
Google accepts a developer client or scope. The subsequent manual retry returned
`UNREGISTERED_ON_API_CONSOLE`. The follow-up uses the original Google-signed
installed Gmail APK as an existing client. See the
[Gmail acceptance record](research/microg-gmail-validation-2026-11-05.json) for
the three runtime fixes, actual mailbox loading and validation limits. The
follow-up also reuses the existing pinned MediaStore contracts from the stability
branch: Gmail's new-message screen calls `getPickImagesMaxLimit()`. The updated
local build opens that screen without the previous linkage failure. A later
contacts task exposed a missing standard Apache library JAR in the experiment;
completing that existing runtime artifact removed the background failure. The
composer remained active during the recorded observation, and the user then
manually sent a message and reported success. The agent entered no message text
and sent no mail; attachments and independent delivery tracing remain untested.
See the [composer validation record](research/microg-compose-validation-2026-11-05.json)
and [shared-library follow-up](research/microg-http-library-validation-2026-11-06.json).

## Notification access

Application notification mutation and queries authenticate the owning package.
In protected mode, denied or revoked `POST_NOTIFICATIONS` suppresses notification
content in toasts, listeners and active-notification queries. Foreground-service
bookkeeping continues independently. Revocation removes existing stored/displayed
content.

Notification-listener access is a separate special-access decision, denied by
default even when a manifest declares a listener. The host grants or revokes it
through the real notification service API:

```text
com.gesher.server.RuntimeCommands notification allow-listener PACKAGE/CLASS
com.gesher.server.RuntimeCommands notification deny-listener PACKAGE/CLASS
```

Invoke these through the configured host runtime as described above. Grants are
persisted and bound to verified signer identity, or exact code for unsigned
developer APKs. Listener registration, reads and cancellation require an
authenticated owner and a currently authorized registered listener token;
ordinary dangerous-permission approval does not authorize a listener.

Stored notification content/action PendingIntents retain creator UID and code
identity. Tests recreate services with empty in-memory notification and
PendingIntent state, then deliver both restored clicks through the real dispatch
path. Changed creator code cannot load or consume those stored capabilities.

## Build and offline validation

Build Java against the pinned framework and Android core module, then assemble
it with the matching rebuilt native runtime:

```bash
app/build.sh out/app --framework-classes out/framework-classes.zip --core-classes out/coremod
tests/dex-services/build.sh out/app --framework-classes out/framework-classes.zip --core-classes out/coremod --app-classes out/app/gesher-app-classes.jar
tests/apps/devsvc/build.sh out/app --framework-res out/framework-res.apk --framework-classes out/framework-classes.zip --core-classes out/coremod
tests/apps/microgprobe/build.sh out/app --framework-res out/framework-res.apk --framework-classes out/framework-classes.zip --core-classes out/coremod
```

Use the actual framework-res/class/core output from the pinned AOSP build; the
paths above are placeholders for those artifacts. On Windows, use the original
framework class archive directly: extracting Android class names that differ
only in case loses classes on a normal Windows filesystem. With the pinned AOSP
location sources present (`AOSP_DIR` or `third_party/aosp`), the app build also
emits `com.android.location.provider.jar`. It bundles apksig 8.13.0.
`APKSIG_JAR`, `ANDROIDX_ANNOTATION_JAR`, `R8_JAR` and
`BUILD_TOOLS_DIR` can select downloaded build tools.

Run the source-backed security suite against an assembled runtime directory:

```powershell
powershell -File tests/windows/run-microg-security.ps1 -Dir 'C:/path/to/runtime'
```

The runner accepts `-ServicesDex`, `-DevsvcApk`, `-ProbeApk` and `-EvidenceDir` for
separate build outputs. It creates a fresh protected profile and isolated device.
Source-built fixtures cover DPAPI account persistence/restart, attached-app
rejection paths, owner secrets and PendingIntent preservation, and the same
app PID observing POST denied, granted, then denied. Native consent dialogs are
not automatically accepted. An optional local `-GmsCoreApk` with
`-RequireMetadataSuites` adds offline real-manifest tests; no Google APK code or
Google network access is needed for the base security run.

Track 52 invokes this isolated security runner and also runs `MicrogTest` for
opt-in, signer/integrity rejection and the synthetic fallback. Optional `GESHER_MICROG_TEST_APK`,
`GESHER_MICROG_TEST_COMPANION_APK` and `GESHER_MICROG_TEST_GSF_APK` add official
artifact checks. Synthetic compatibility track 93 does not establish real FCM,
real sign-in or microG fused-location operation.

Local integrated tests passed real test-authenticator delegation, token
cache/invalidation, interactive continuation, custom-token expiry and opaque
sessions. Actual DPAPI storage and restart recovered fake passwords, user data
and tokens. Attached probe runs passed while the owner confirmed unchanged
secrets/authenticator counters and its original PendingIntent capability.
Offline notification policy, explicit listener decisions and stored-click
restoration also passed. Offline job tests passed owner/namespace isolation,
unknown PID/UID rejection, legitimate scheduling and pending-bind code-replacement
checks. The final integrated run also passed actual attached JobService work,
content observer/notification denials and delayed sync authorization, including
grant revocation between observer callbacks. All 36 checks passed on the same
source-built Java runtime used for the final real FCM cases.
A complete Windows CI/installer pass remains separate from these targeted results.

## Ordinary APK install sessions and declared component processes

Services, activities, providers and broadcasts now select the process declared in
their manifest. Sibling processes retain the same authenticated package identity
and assigned UID. Provider installation and publication are restricted to the
provider's declared process. This corrected the original Play Store's startup
component-graph cast failure; reaching its login screen did not establish catalog
or download support.

PackageInstaller supports caller-owned ordinary full-APK sessions. The server
checks the current installer code identity, bounds staged files, verifies and
freezes the complete APK set, and reuses the existing Installer signature/update
checks. Every commit requires a fresh default-No host installation dialog.
Caller flags and claimed package names cannot supply silent-install authority.
Stale installer sessions release their quota, and callback registrations use
Binder identity and death cleanup.

Staging permits 8 GiB per APK/file and 32 GiB per session, with at most four
sessions per owner, 16 sessions overall and 16 active writers. Thus staged data
can reach 128 GiB for one owner or 512 GiB across owners. These are upper bounds,
not disk-space reservations; full-volume I/O still fails normally. Streams use
64 KiB buffers, and the separate 64 MiB dex-metadata limit remains unchanged.

The Android FileBridge protocol uses a small server-only Windows named-pipe JNI
library. Its actual pipe handles survive Binder transfer. A process-local socket
descriptor did not. Cancellation uses repeated nonblocking CancelIoEx calls while
the writer owns descriptor closure, so abandon does not wait for the client's
descriptor to close.

The [recorded prototype trial](research/microg-package-installer-validation-2026-11-06.json)
passed 46 offline checks, real two-process APK write/fsync/close/readback, native
role denials, and 20 retained-descriptor abandon/cleanup cycles. The user then
manually approved one signed synthetic APK: the real server returned success
through an authenticated callback and published identical APK bytes. These
measurements identify the frozen prototype artifacts and predate integration on
the updated main baseline. The later real Play Store trial is recorded below.

`tests/windows/run-package-installer.ps1` is the noninteractive regression runner.
It runs the native transport checks and actual Binder stream, cancellation and
unprivileged-role tests in a fresh disposable device. Its client never commits,
so CI cannot open an installation consent dialog. Track 52 invokes it through
the offline microG security runner. The native test executable is a CI fixture
and is omitted from the installed product.

Sessions accept bounded safe filenames and identify APKs by their parsed contents.
Associated dex metadata is validated with the framework's DexMetadataHelper;
unmatched or invalid sidecars fail before consent. Application metadata has a
bounded PersistableBundle round trip. Installer-supplied checksums are verified
advisory records and never establish APK trust or replace signature checks.
V4/fs-verity sidecars remain explicitly unsupported.

Inherited/split-removal installs, APEX, rollback execution, data loaders,
multi-package sessions, transfers and the raw write(PFD) API remain
unsupported. Installer-source attribution remains unknown. The bounded rollback
service reports no available rollback history; it does not advertise rollback
execution or invent network-usage statistics.

Ordinary installed APKs can also request complete removal for user 0 with flags 0.
Gesher supplies a fresh default-No host confirmation for each request. This is a
user-mediated runtime extension: it does not grant Android's `DELETE_PACKAGES`
permission or give a store silent removal authority. The original caller process,
caller code, target code and requested version are checked again after approval.
System addons are rejected. A committed authenticator uninstall retires its owned
accounts and their sync work; other providers' accounts remain intact.

Removal retires the original installed generation before stopping its processes.
It revokes client grants and pending work, quarantines code and app-specific data,
and sends removal events only after durable registry commit. Failed registry writes
restore staged paths; incomplete recovery blocks subsequent publication. A reinstall
keeps its allocated UID but receives fresh data and no old client account grants.
Other providers' accounts and credentials remain intact. See the [removal contract](research/package-uninstall.md)
for the supported flags, recovery and regression-test scope. Actual Store removal
is recorded separately from the synthetic tests and remains unverified on the
final adapter after that requested reset. Original Play uses the legacy
`PackageManager.deletePackage` route; it now forwards to the same confirmed broker
instead of an empty package-manager stub.

Changed durable installs invalidate package-info caches and publish package
lifecycle events after the installer lock is released. Registered observers
receive PACKAGE_ADDED and update PACKAGE_REPLACED; the updated package also gets
an explicit MY_PACKAGE_REPLACED. Failure and unchanged APK content do not invent
a package change. Global events retain the runtime's existing implicit-manifest
delivery restrictions; full legacy Android app-start-mode eligibility is not
implemented here.

## Measured original Play Store and Gemini trials

The isolated November 6 trial used original signed Google Play, Google app and
Gemini APKs with the installed microG account. The Store displayed its actual
catalog and search, downloaded Markor, and installed version 158. A separate
package-manager query verified the installed APK and signer; the APK SHA256
matched the downloaded 11980325-byte file. The installed app opened its own
first-run tutorial. The user completed Gemini's consent screens manually and
reported reaching a working chat. A later fresh Store installation of Fossify
Calculator version 10 and opening it succeeded on the package-completion fix;
its installed APK, signer and UID mapping were independently checked. No account names, credentials or chat content
are included in the [sanitized record](research/microg-play-gemini-validation-2026-11-06.json).

The local network blocked the Store's download servers. This trial used an
explicitly approved Google-only local CONNECT relay through the user's SSH host.
TLS remained end to end; the relay did not inspect credentials, signed links or
payloads. This was an experiment-specific route, not a system proxy change or a
bundled Google endpoint tunnel.

The proprietary Play Store and microG Companion both use `com.android.vending`.
The Play experiment used a separate profile without Companion. These trials do
not bundle or redistribute Google's APKs, establish paid purchases or DRM, or
show that every application works. Their earlier receipts remain historical
measurements rather than claims about every later artifact.

WebView provider creation is lazy so applications can disable WebView during
Application initialization. The provider lock still arbitrates actual first use
against disablement; suffix directories remain isolated, and a suffix that
Windows would alias (case, a trailing dot) gets its own escaped directory. The
exact-launch CLI follows the retained process generation of the resolved
activity, including named processes, instead of taking a sibling's result.
The wire format distinguishes an unavailable result from a real MIN_VALUE exit;
the existing native `-1` unknown-exit ambiguity remains.

A matching framework, application jar, native helpers and complete boot-image
chain are required. The focused WebView and process tests loaded all five image
spaces in actual launcher, server and application processes. Replacing only an
application jar while retaining stale downstream boot images is insufficient.
One Store launch after updating the runtime timed out before attachment; a warm
retry succeeded. The trial establishes the measured flows and does not establish
reliable cold startup.

## Account selection

`AccountManager.newChooseAccountIntent` routes its exact Android platform component
to a server-owned Windows chooser. The source activity, application thread, Binder
PID and installed package must match. Account names remain in the trusted dialog
until the user explicitly selects a row, including when there is just one row.
Cancel is the default. Source death, finishing or package replacement invalidates
the request. Filters and explicit authenticator visibility denials remain effective;
an unset client policy can be offered for manual selection without exposing it in
ordinary account enumeration.

Selection persists user-managed visibility for the original caller's code identity
and returns only Android's account-name/type result. It grants no credential scope
or authenticated status. Add requires an explicit user action and account-type
choice, uses the installed authenticator's validated activity/session, and returns
to account selection without granting visibility automatically. Missing native UI,
invalid responses and unsupported requests cancel instead of synthesizing an account.

An activity starting another package can pass its captured window mode to that
package's fresh process. Its application thread, PID and package must match its
activity token. A tokenless Context start instead requires that same process to
own a front, non-hidden activity that is launching, resuming or resumed.
Explicit host choices for the target, including headless and hidden,
take precedence. Inheritance is transient start metadata and does not change the
host policy map or later background service/provider starts. A process started
implicitly headless by a background service can install graphics for a new approved
activity without restarting that service. A typed lifecycle capability rechecks the
target PID/UID, token, installed code, lifetime and current explicit policy; only
that activity's roots and popups may appear on the desktop. Unapproved roots remain
offscreen. Existing headless ViewRoots are preserved; upgrading those roots requires
a separate relaunch and is not attempted here.

## Ordered broadcasts

Ordered broadcasts keep their initial result, receiver priority and required/excluded
permissions. Both registered and manifest receivers explicitly acknowledge completion,
including `goAsync`, before their results reach the next receiver. Abort skips the
remaining receivers while retaining the final caller callback; `FLAG_RECEIVER_NO_ABORT`
prevents that skip. The original sender process and installed code receive one final
callback even when every recipient was filtered out. Dead or replaced sender code
does not receive a callback intended for its old generation.

Each process has one acknowledged receiver slot shared with ordinary manifest work.
Independent chains can progress in other processes. Receiver and total deadlines,
queue/payload limits and process-generation retirement prevent an old timed-out finish
from consuming another delivery. Mutable sticky and app-op-checked acknowledged
broadcasts remain explicitly unsupported. The canonical offline regression exercises
real two-APK framework dispatch, delayed `goAsync`, a separate manifest process and
the caller's final receiver after garbage collection.

## Current limits and trust boundary

- Only Android user 0 exists. There are no work profiles or cross-user account,
  component or URI grants.
- Automatic URI grants from Intent flags, URI owner-token grants and persistable
  URI permissions are unsupported. Persistable and owner-token grant APIs fail
  explicitly; automatic Intent flags do not create grants. A URI's presence
  alone does not authorize access.
- The device-idle service reports no Android battery-optimization exemption;
  Windows does not supply Android Doze. The expanded runtime has not completed a
  new full visual Self-Check run. Earlier green signature checks and synthetic
  Companion checks must not be presented as a complete current pass.
- One Google account's manual sign-in and measured application trials do not
  establish general account compatibility. Real microG fused location, Play
  Integrity, proprietary billing and DRM remain unvalidated. FCM still needs network loss/recovery, long
  idle and multiple independently registered client coverage. The earlier FCM
  trial passed cold delivery and automatic microG crash recovery. An earlier
  publication was not observed in MCS within 40 seconds; a retry on that same
  unchanged connection succeeded. Its cause remains unresolved, so the measured
  passes do not establish reliable long-term delivery.
- Installed device launches use per-package AppContainers and service-owned data
  ([sandbox.md](sandbox.md)). Explicitly unisolated apps have desktop-user
  privileges; standalone desktop-identity execution does not protect private
  data from same-user Windows malware. This microG integration remains
  experimental: its account/network and installed-runtime qualification limits
  above still apply. Use trusted APKs and test accounts while evaluating it.
