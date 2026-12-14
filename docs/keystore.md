# AndroidKeyStore

Gesher installs an `AndroidKeyStore` JCA provider in each app process
(`app/java/com/gesher/app/AndroidKeyStore.java`). Android's provider talks to the
keystore2 service and KeyMint; Gesher has neither, so the keys are software keys
kept in the app's data directory (`.gesher-keystore`). They have no hardware or
user-authentication binding. Their persisted store is encrypted with Windows
user-scoped DPAPI under the runtime's Windows identity. The provider is not an OS
isolation boundary between processes of the same Windows user.

## What apps get

- KeyGenerator `AES` and `HmacSHA1`/`224`/`256`/`384`/`512`, KeyPairGenerator `RSA`
  and `EC` (with a self-signed certificate), KeyFactory `RSA`, `EC`, and
  SecretKeyFactory `AES`/`Hmac*` for `KeyInfo`, initialized with a
  `KeyGenParameterSpec` (or the deprecated `KeyPairGeneratorSpec`).
- Imports through `KeyStore.setEntry` with `KeyProtection`. RSA and EC private keys
  can also be stored with `setKeyEntry` without one.
- Keys are opaque handles: `getEncoded()` and `getFormat()` return null and private
  keys expose no key material (`RSAKey`/`ECKey` only, as Android's).
- Every `Cipher`, `Mac`, `Signature` and `KeyAgreement` initialization checks the
  key's stored authorization: purpose, digest, block mode, encryption and signature
  padding, the OAEP digest, randomized encryption (no caller IV), and validity
  (`KeyNotYetValidException` before the start, `KeyExpiredException` after the
  origination end for encryption and signing, after the consumption end for
  decryption and verification). Denials are `InvalidKeyException`s, as on Android.
  Public-key operations are ordinary software operations.
- A key that no longer exists (deleted, replaced under its alias, or used up) is
  `KeyPermanentlyInvalidatedException`, as Android's provider reports keystore2's
  `KEY_NOT_FOUND`.
- Usage counts (`setMaxUsageCount`, generation and `KeyProtection` imports), as keystore2
  enforces them: each finished operation with the private or secret key (`doFinal`,
  `wrap`/`unwrap`, `sign`, `generateSecret`) uses the key once, an operation that is reset
  or abandoned does not, and the last use deletes the key. An operation that finishes
  after another took the last use fails (`ProviderException`, `SignatureException` or
  `IllegalStateException`) without returning its result. The count is shared by the
  app's processes through the store.
- `KeyInfo` reports the stored authorization, the uses left
  (`getRemainingUsageCount()`), `SECURITY_LEVEL_SOFTWARE`,
  `isInsideSecureHardware() == false`, and no user authentication.

User authentication (`setUserAuthenticationRequired`, `setUserAuthenticationParameters`)
is refused as Android refuses it on a device without enrolled biometrics and without a
secure lock screen, which is what Gesher reports (`KeyguardManager.isDeviceSecure()` is
false and no biometric authenticator exists, ADR 0091): `KeyGenerator.init` and
`KeyPairGenerator.initialize` throw an `InvalidAlgorithmParameterException`, and
`KeyStore.setEntry` a `KeyStoreException`, caused by an `IllegalStateException` with
Android's message ("At least one biometric must be enrolled ..." when a Strong biometric
alone is allowed, "Secure lock screen must be enabled ..." when the device credential is).
No key requiring authentication is created, so `UserNotAuthenticatedException` and
invalidation by biometric enrollment do not arise; Windows Hello confirms the device
credential for BiometricPrompt but cannot yet release a keystore key (ADR 0091, phase 3).
`setInvalidatedByBiometricEnrollment` and `setUserAuthenticationValidWhileOnBody`
without authentication change nothing, as on Android.

Refused at initialization (`InvalidAlgorithmParameterException`, `KeyStoreException` for
imports), because Gesher cannot enforce them: user presence or confirmation, the
unlocked-device binding (the Windows session lock is not connected to the keystore),
rollback resistance and key attestation; StrongBox is refused by `generateKey` /
`generateKeyPair` (`StrongBoxUnavailableException`).

A `KeyPairGeneratorSpec`, and a private key stored without `KeyProtection`, get
Android's legacy authorization: every digest and padding the algorithm supports,
without randomized encryption; encrypt, decrypt, sign and verify for RSA, sign and
verify for EC. Whether Android's legacy EC authorization also allows key agreement
was not confirmed against a device; Gesher does not grant it.

RSA details, as Android's provider:

- OAEP uses MGF1 with SHA-1 unless the app passes an `OAEPParameterSpec`; another
  MGF1 digest needs the key's `setMgf1Digests` authorization. Gesher passes the full
  spec to the platform provider, whose own default may differ (Conscrypt uses the
  OAEP digest), so the result does not depend on it. A public-key encryption done
  outside the keystore with a provider's default MGF1 digest can therefore fail to
  decrypt, as on Android; pass the spec explicitly.
- `Cipher` in encrypt mode with the private key is a raw signing operation
  (NoPadding or PKCS#1): it needs the sign purpose and the NONE digest.
- The Bouncy Castle names `RSA/None/...` are accepted.
- `Signature.setParameter` throws `UnsupportedOperationException` and the
  deprecated `getParameter` returns null, as Android's; PSS uses MGF1 with the
  signature digest.
- Decryption accepts only an `OAEPParameterSpec` (or none) for OAEP, with the
  default empty label, and no parameters for the other paddings.
- A `Cipher` or `KeyAgreement` instance reused after `doFinal`/`generateSecret`
  starts a new keystore operation, which is authorized again: a key past its
  validity end or deleted meanwhile is refused (`ProviderException` from the
  cipher, `IllegalStateException` from the agreement).

## Keys from earlier Gesher versions

The trusted host archives original bytes whose historical authentication
requirements were not persisted, before application startup. This includes GKS1
and nontrusted entries without authorizations in the intermediate formats.
`GKA1` is the host-sanitized metadata format: aliases, dates and public certificates
remain visible, but unknown-authorized key material is absent. Accessing such a
key throws `UnrecoverableKeyException` / `UnrecoverableEntryException`.

Main's explicit persisted authorizations remain intact, including purpose, digest,
mode, padding, validity and remaining uses. They are never replaced with a broader
legacy authorization merely because a historical record omitted its policy.
Modern non-authenticated entries written by the earlier PR format are recognized
by a complete structural parse. An ambiguous nonempty old format fails closed,
retaining its original bytes. The collision between draft PR GKS3 encryption and
main's GKS3 revision format cannot establish a safe interpretation; unknown data
is preserved instead of being granted fabricated authorizations.

## The store

- One file per app, shared by its processes. `GKP1` is the DPAPI envelope, which
  deliberately has a separate namespace from main's GKS1 through GKS5 plaintext formats.
  Its inner records use GKS4, GKS5 for usage counts, or GKS6 when archived metadata
  is retained (an archived flag before each key encoding, and usage-count fields
  in every authorization). Valid unencrypted stores are sealed on first access,
  including read-only application requests. Older runtimes cannot read GKP1.
  Serialization and DPAPI protection finish before a temporary file exists;
  no plaintext write fallback is available. Writers hold a bounded lock file
  (`.gesher-keystore.lock`), reload the file, and publish a new version by writing
  a temporary file and renaming it over the store. A temporary file present while
  the lock is held was left by a writer that died before publishing; the next
  writer removes it. Format GKS1's writer deleted the store before renaming its
  temporary (`.gesher-keystore.tmp`): with no store next to it, that temporary is
  the newest version and is adopted as the store; next to a store it is kept as
  `.gesher-keystore.abandoned-<time>-<id>`. It is never deleted.
- Keys made before the app's Application exists are kept in memory and merged
  into the store once it does; one under a hidden entry's alias first moves the
  hidden entry's bytes to a side store, as any replacement does.
- Readers compare the file's modification time and size with the version they read
  and do not open an unchanged file.
- A stored private key of another algorithm (DSA, which older versions accepted)
  is hidden from apps and kept unchanged in the file; the other keys stay usable.
  An app does not see the alias, so it may create or delete a key under it: before
  the hidden entry is replaced or removed, its bytes are written, under the lock,
  to a store file of its own, `.gesher-keystore.preserved-<time>-<id>`.
- A file that cannot be parsed is renamed to `.gesher-keystore.unreadable-<time>-<id>`
  (its bytes are kept) and the app continues with an empty store. KeyStore reads
  never throw for an unreadable or temporarily inaccessible store; an I/O failure
  keeps the last version the process read.
- Raw key bytes are cleared from the provider's own buffers after use.

## Validation

`tools/test_android_keystore.py` (framework CI job) runs the provider classes on a
JVM with the platform JCA providers: generation, imports, allowed and denied
operations for each authorization (purposes, digests, block modes, paddings, randomized
encryption, validity, usage counts), `KeyInfo` values, the user-authentication refusals
and their exception types, StrongBox refusal, the GKS1 rewrite, unchanged-file reads,
quarantine of an unreadable file, abandoned temporary files, and two writer
processes sharing one store. `tests/apps/keystore` is a signed fixture app using the
same API; the package job runs it on the installed Gesher runtime
(`run-windows.ps1`). No CI job runs it on Android.

## Threat model and validation limits

The installed launcher requests the private service runtime for ordinary device
commands. It uses `NT SERVICE\GesherProtectedRuntime` and restrictive
service/package ACLs, so the desktop user cannot read another isolated package's
files or invoke DPAPI as the private identity. This remains a software keystore:
key operations execute in the admitted application's process, and keys are not
claimed to be hardware backed or resistant to compromise of that application,
the trusted service, an administrator or the Windows kernel.

Existing desktop-user data is imported only through the elevated migration
transaction. It preserves a private recovery copy, rewraps known DPAPI records
under the destination identity, verifies the new tree and retires the original
readable bytes before allowing startup. Retained read handles, unsupported
directory streams and ambiguous recovery state cause migration to fail. Changing
an individual application's isolation setting rotates that package's CE/DE data
under a stopped-installation fence; approval exposes only the selected package's
current data to the desktop identity. The setting intentionally removes that
package's protection from same-user malware.

Portable and explicitly retained legacy desktop-identity execution have the
desktop user's DPAPI protection. Same-user malware can invoke DPAPI as that
user; those routes do not establish the separate-identity protection above.
The new installed default and its migration, update, clear-data, backup, recovery
and opt-out paths still require complete installed-runtime qualification before
issue #783 can be considered closed.

The framework workflow retains the full opaque-key/authorization operation
contracts and adds Windows 2022/2025 host JVM persistence tests using the real
production DPAPI JNI implementation. Linux uses an explicitly isolated AES-GCM
serialization fixture, providing no Windows protection evidence. Known-policy
historical compatibility fixtures supply explicit authorizations; independent
unknown-policy fixtures verify refusal and byte preservation. Neither host JVM
nor a lowbox DPAPI primitive test establishes full service-identity ART execution.
