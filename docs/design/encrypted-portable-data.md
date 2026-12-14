# Encrypted portable application data

Maintainer direction, 2026-12-04: retain full data portability with encryption.
Copying a stopped portable installation must copy its applications and data;
the target PC must unlock it explicitly. Runtime-only portability and an
automatic unprotected portable mode do not satisfy this decision.

This document describes implementation requirements. It is not a claim that
portable save/unlock/restore is already implemented or qualified.

## Required behavior

- Store an authenticated encrypted profile in the portable Data folder. Use a
  password which works on another PC, rather than relying on the originating
  Windows account's DPAPI identity. Never store its password beside the data.
- Run unlocked applications in the existing private service and package
  AppContainers. The portable drive must never receive a plaintext working
  profile. Record the portable mode in authority-owned state so an ordinary
  client cannot bypass unlock by omitting a request flag.
- Stop every user of the source profile before saving. Flush a new encrypted
  snapshot, then publish it atomically without replacing an unverified object.
  Shutdown reports success only after the portable save commits. A removed or
  full drive leaves the previous committed snapshot and recoverable private
  state, and reports the save failure. Copy/remove the folder after shutdown.
- Restore into a new authority-private generation. Check the entire envelope,
  archive structure and completion marker before admission. Rebase installed
  code paths to that generation even while the original populated copy exists.
  Copying the portable folder must produce independent mutable profiles.
- Convert known DPAPI account/keystore records under the source service token
  directly into the encrypted stream, and protect them under the destination
  token on import. An encrypted ZIP containing unchanged machine-bound DPAPI
  blobs is not cross-PC portability. Do not silently discard grants or keys
  which cannot be restored; surface the actual limitation.
- Keep secrets out of argv, environment variables, logs and public receipts.
  First password setup requires the authenticated elevated administrator
  consent already used for private backup/migration: selecting a new password
  can otherwise export a previously protected custom profile. Later unlock of
  an existing snapshot proves its password without another setup elevation.
  Password entry has the Windows desktop's credential-entry threat boundary;
  it does not claim protection against compromised input software or Windows.
  Access to the password grants access to the portable snapshot's contents.

## Envelope primitive

`portable_data_cipher.cc` provides a bounded file-envelope primitive using
Windows CNG AES-256-GCM and PBKDF2-HMAC-SHA256, including streaming archive
callbacks which do not require plaintext staging files. The authority's private
profile lifecycle and structured password entry now use this primitive. Its focused Windows fixture also
checks independent Java crypto interoperability; that does not qualify actual
private-account profile transfer.

Version 2 starts with a 96-byte header: ASCII `GSHRPV02`, little-endian u32
version 2, PBKDF2 iterations 600000, chunk limit 1048576, reserved zero,
32-byte password salt, 8-byte random nonce prefix and 32-byte random snapshot
salt. Password input is exact UTF-8 bytes. PBKDF2 derives a 256-bit master key;
HMAC-SHA256 with that key over ASCII `Gesher portable data snapshot key v2`
followed by the snapshot salt derives each snapshot's AES key. An unlocked
authority session can retain the master key and public password salt, erase the
password, and save new snapshots with fresh independent keys. The owning key
object erases its secret on destruction. Deriving a key does not authenticate
the password: full snapshot authentication still precedes profile admission.
Version 1 was an unshipped primitive used only with synthetic temporary files.

Each frame contains little-endian u32 sequence, plaintext size,
and final flag, followed by ciphertext and a 16-byte GCM tag. The nonce is the
prefix followed by the frame's four sequence bytes. Header and frame together
are the authenticated additional data. The supported work factor is validated
before derivation, and plaintext is bounded to 512 GiB.

Every data frame is nonempty. A separately authenticated empty final frame is
mandatory; missing final frames, wrong order, oversized frames and trailing
bytes fail. Decrypting a verified prefix does not make an archive valid: callers
must finish authentication and roll back all private staging on any failure.
The streaming archive integration must avoid plaintext temporary key material
and validate names, duplicates, lengths, links, alternate streams and extended
attributes before publishing a generation.

The archive reader now restores a verified stream into an empty authority-private
staging tree. It checks parent order, leaf and stream names, duplicate object
creation, entry/metadata/payload limits and the archive footer; new objects use
the destination identity's ACL. Known account and keystore plaintext is protected
with destination DPAPI directly from scrubbed RAM. Extended attributes, alternate
streams and basic metadata must restore successfully. Its public entry point
requires LocalSystem and never publishes the staging tree. `PortableProfile`
adds an authority-owned mode/recovery journal, explicit password proof for a
cached profile, protected staging publication and desktop-authorized encrypted
snapshot replacement. Session teardown joins profile writers before committing;
failed saves retain the old snapshot and private cache and return an error,
including a later shutdown after the realm has already stopped. Open/import
streaming observes service cancellation. Saves on shutdown finish before the
identity is unloaded; a maintenance worker keeps other profiles' IPC available.
The localized password dialog and secret IPC channel are present. They still
require actual desktop and cross-PC qualification before the feature is ready.

## Windows consents after copying

Each fresh import creates a new random Windows consent context in an
authority-owned private file. The same local generation keeps its context
across restart. Android app data, accounts and keys are preserved. Windows
document IDs, PC storage selections and per-app isolation approvals belong to
their original context, since the same drive letter/path on another PC can
name entirely different files. Their stored records are retained, but the
copied profile requires a fresh real Windows selection/approval. The password
dialog explains this requirement. The initial encryption of an existing local
profile accepts its existing local approvals; importing any snapshot mints a
new context and never imports that exception. Desktop request environment
overrides cannot select the authority's context.

## Qualification

Keep the populated-copy, original-profile isolation, update preservation,
installation consent, actual Android execution and host-integration assertions
in PortableRuntimeChecks. Adapt observation to privileged private state and
encrypted persistence, not to missing application data. Add wrong-password,
tamper, truncation, interrupted save/import and recovery cases. Transfer DPAPI
records between genuinely distinct Windows identities/PCs and verify the real
software key and account operations after import. A same-account roundtrip or
an isolated CNG fixture is insufficient for cross-PC qualification.

The file archive preserves WebView2's app-local user-data folder as opaque
files. Its browser-managed credential formats are not decoded by the GKP1/GAC2
conversion, and the key/account fixture below does not qualify browser sign-in
state on another Windows identity. Preserve that distinction in release claims;
browser-session portability needs its own real cross-PC evidence and, where
necessary, verified format conversion. Disabling browser encryption is not a
portability mechanism.

The required `portable-transfer-source` (Windows 2022) and
`portable-transfer-target` (Windows 2025) jobs now exercise a separate, initially
absent private profile containing exactly one signed synthetic fixture APK.
The source creates AES/HMAC keys and an account through public Android APIs,
then approves the real isolation transition and verifies the same keys again.
Export of this dedicated fixture requires its single-package and code-digest
guards; the populated runtime-test profile is never exported. The target must
unlock the ciphertext, decrypt the original message, reproduce its HMAC,
retain key authorizations and read the original account password/token/data.
The old isolation receipt must remain stored but inactive. Evidence uses the
same commit, independent CI job identities and distinct Windows builds; it
does not publish Windows host/account identifiers. These jobs are wired but
have not yet passed on the integrated candidate.

Export first proves the ordinary private DPAPI identity. A GKP1 key which was
moved to the desktop by an approved isolation transition requires an exact
protected installation owner and committed desktop-mode journal before using
the retained desktop token. Missing ownership state is an error; there is no
blind token fallback. Accounts always use the private service identity.
