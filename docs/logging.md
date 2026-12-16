# Persisted logs and credential redaction

On Android, logcat is an in-memory ring buffer in `logd`. An application reads
only its own records, and other records need the privileged `READ_LOGS`
permission ([Logcat](https://developer.android.com/tools/logcat),
[`READ_LOGS`](https://developer.android.com/reference/android/Manifest.permission#READ_LOGS)).
The buffer does not survive a reboot. An app process's stdout and stderr go to
logcat (`System.out`/`System.err`) or to `/dev/null`.

Gesher has no `logd`. It keeps each process's log in files in the profile's
logs directory (`%LOCALAPPDATA%\Gesher\logs` by default, `$GESHER_LOGS` to
override; see `Device.logsDir`):

| File | Written by |
| --- | --- |
| `<package>.log.logcat` | Binary `GOLG` record stream (`GESHER_LOG_FILE`, `compat/posix/src/logging.cc`). `logcat` reads it. |
| `<package>.log` | The app process's stdout and stderr: liblog's stderr echo (Java `Log`, host liblog's forwarded logger, the guest `__android_log_*` in `compat/bionic/stdio_bionic.cc`) and `System.out`/`System.err`. |
| `system_server.log`, `binderd.log`, `servicemanager.log` | The device's own processes' stdout and stderr. |
| `<package>.crash.log` | App crash notice reports (`CrashReport`, [app-crash-notices.md](app-crash-notices.md)). |

These files last longer than logcat and are easier to collect: backups,
support requests and the Control Center's "Open logs location" all reach them.
Applications and libraries log credentials at debug level because they expect
logcat's limits. microG, for example, logs Google OAuth access tokens
(`getAuthToken: ya29.…`) and the GCM `auth_token`. Gesher therefore replaces
credential values with `<redacted>` **before** they are written to any of these
files. This applies to every package and every priority.

## What is redacted

Values are replaced and the surrounding text is kept, so the log stays useful:

- Google token formats, wherever they appear: `ya29.` access tokens,
  `aas_et/` master tokens, `oauth2_4/` codes, and `1//` refresh tokens (at least
  20 token characters, and not after a letter or digit, because `1//` also
  appears in ordinary text). The prefix is kept (`ya29.<redacted>`).
- `Bearer <token>`.
- `key=value`, `key: value`, `"key": "value"` and `key='value'` whose key ends
  with `token`, `secret`, `password`, `passwd` or `cookie`, or is
  `authorization`, `auth`, `apikey` or `api_key`, ignoring case. This covers
  `auth_token`, `authToken`, `securityToken`, `access_token`, `refresh_token`,
  `id_token`, `Token`, `client_secret`, `Passwd`, `Cookie`, `Set-Cookie` and
  `Authorization`. An unquoted value ends at whitespace or at one of
  `, ; & ) } ] " '`. A quoted value ends at its closing quote, not at an
  escaped one (`\"`). The same forms inside an escaped JSON string
  (`{\"access_token\":\"…\"}`, a JSON body logged as a string) are
  recognized too. A value of `true`, `false` or `null` is a state, not a
  credential, and is kept (`setCookie: true`). A bare `auth:` is a common
  message prefix, so `auth` is a credential key only with `=` or as a quoted
  key (`auth=…`, `"auth": "…"`). `Authorization`
  and `…cookie` header values run to the end of the line (`Bearer x`,
  `a=1; b=2`).

Matching uses ASCII only. Other bytes, such as UTF-8 text, pass through
unchanged, and a value is never cut inside a multi-byte character. Redacting
text that is already redacted changes nothing.

## Where it happens

The rules are implemented twice, with the same tests
(`tests/logging/redaction_vectors.inc`):

- Native: `gesher::logging::RedactCredentials`. `Record` applies it before
  framing a `GOLG` record, so the length fields describe the redacted text. A
  message that grows past the 4096-byte field is cut at the field's limit, as
  any long message is. The host liblog logger
  (`compat/posix/src/android_log_write.cc`) gives the forwarded stderr logger
  the redacted message. The guest liblog (`LogWrite` in
  `compat/bionic/stdio_bionic.cc`) redacts before both sinks. The format
  arguments of `__android_log_print` are joined before redaction, so a token
  split across them is still found. Scanning is one pass with no regular
  expressions. A message with no credential allocates nothing, and the
  record's lock-free fast path is unchanged.
- Java: `com.gesher.app.LogRedaction`. `GesherAppProcess`, `Main` and
  `SystemServer` install it on `System.out`/`System.err` at startup. It
  redacts each line before writing it. A complete line is written at once. A
  partial line waits for its newline, an explicit flush, exit or 8 KiB, so
  `print("ya2"); print("9.…")` is still recognized. `CrashReport` redacts the
  stack trace text.

Records are redacted when they are written, so `logcat` (Gesher's reader of
the persisted buffer) shows the redacted text, including to the app that
logged it. Log APIs, tags, priorities, loggability properties and record
framing are unchanged.

## Logs from earlier versions

When the device starts, `Launcher` rewrites the logs directory once, before any
of the device's processes run (`LogRedaction.scrubLogs`):

- Text logs are streamed through the same redaction into a temporary file. The
  temporary file replaces the log only when something changed.
- A `.logcat` file is rewritten record by record with corrected lengths. A
  broken tail (a writer killed during an append) is dropped and the records
  before it are kept, so `logcat` can read them again. A file that does not
  start with a valid record is deleted, because it cannot be redacted and
  `logcat` cannot read it anyway. Leftover `.redacting` temporary files from an
  interrupted pass are removed.

The marker file `.credentials-redacted-v1` records the pass. If a file cannot
be replaced (for example, another program holds it open without delete
sharing), the marker is not written and the pass runs again at the next start.
Gesher's own processes hold a package's `.log` with delete sharing, so a
process left from an older device does not block the replacement; its later
output goes to the replaced file and is not kept. The pass scans every log
once (a few hundred MB/s on a JIT), so a profile with very large `.log` files
starts the first device more slowly once.

## Limits

- Bytes a process writes straight to its stdout/stderr descriptors from
  native code (`write(2, …)`, `printf`), other than through liblog or Java's
  `System.out`/`System.err`, are not filtered.
- Credentials in formats other than those above are not recognized. Examples
  are an unlabeled opaque session ID and a key name that is not on the list
  (`X-Goog-Api-Key`).
- A credential split by an explicit flush in the middle of a Java line, by
  the 8 KiB bound of a Java line without a newline, or by a native stderr
  write in the middle of one, is redacted only in the part that still
  matches.

## Protected runtime diagnostics (0.4 and later)

The installed protected runtime writes active logs under
`%ProgramData%\Gesher Protected Android\<desktop SID>\desktop-<profile hash>\logs`.
The profile hash is SHA256 of the native launcher's normalized profile encoded as
UTF-16LE (the default profile hashes the empty string). Broker lifecycle records
`protected-startup.log` and `protected-installation.log` are in the installed
`Gesher Raw USB Broker` directory. When the system server ends before the
device is ready, the startup record carries its own exit code when available
(`system_server_exit=0x...`). The existing `broker_exit=0x...` field records a
broker exit detected during the Binder-authority handshake. These codes may be
an NTSTATUS such as `0xc0000135` when Windows could not start the process, or the
status the guest exited with. They are the first clue when the process ended
before writing its log. Failure to query an exit code does not change the
startup failure's original status or stage.
The old profile logs still contain Control
Center diagnostics and pre-migration history, but are not the active device logs.

The Control Center's **Open logs location** resolves the current native location
without booting the device. For the protected runtime, it displays the actual
path and offers full diagnostics export, including when that folder is already
readable. Explorer selects the resulting desktop-owned ZIP instead of browsing
the protected directory; this avoids Explorer's permission-changing **Continue**
flow. Legacy desktop-owned log folders remain directly browsable. Explorer is
not elevated and protected ACLs are not changed.

**Export diagnostics…**, also available in error dialogs, requests UAC for
protected collection and saves a ZIP selected by the desktop user. The authority
authenticates the original desktop session, including when a different admin
supplies UAC credentials. It collects broker lifecycle records and every regular
file in the active runtime log directory, independently of realm creation,
migration and boot. It opens destination files under the desktop token, rejects
reparse points and hard-linked source logs, and does not change source data.
The unelevated helper adds the desktop profile's logs. Live files are copied to
their initial length; subsequent appends belong to a later collection.

### Startup drive diagnostics

A failure at `data.documents-drive.original-drive-required` with `win32=15`
means saved drive-relative document grants need their original Windows drive
before the first private import. Follow [Importing saved document grants](sandbox.md#importing-saved-document-grants);
do not guess a drive or delete grants. `data.documents-drive.launcher-drive`
with the same code instead means the launcher's drive could not be established.
The remaining `data.documents-drive.*` stages distinguish reading the immutable
binding, locating the source, scanning grants, consent and writing the binding.
They contain no file paths, user identities or saved URIs. Older builds reported
all these operations under `data.desktop-token-user`; that older stage alone
does not identify which one failed.

### Filtered export from the Control Center

The **Export diagnostics…** button, protected-folder export offer and error-dialog
export all ask which archive to create. **Yes** selects personal-detail filtering
(the default); **No** explicitly selects a full archive for private support;
**Cancel** creates nothing. Full export can contain personal information. The
native `export-logs` CLI remains a full collection operation.

Filtering runs on collected copies, never the active logs. The ZIP includes only
the filtered output directory. Original names become `log-NNNN.txt`, and original
collection reports and `root-security.txt` are replaced by a fixed-label
`collection.txt` with collection status and inclusion/omission counts. Binary
logcat and unknown formats are omitted; the process text logs carry the mirrored
messages. Full export retains the originals when that extra evidence is needed.

Known patterns cover credential fields and headers, Google tokens and JWTs,
account protocol records, local Windows user/computer/domain names, absolute
paths, common relative Windows paths, URLs, email addresses, phone/long decimal
numbers, user SIDs and network/device identifiers. Common percent and Unicode
escapes are decoded before matching. Path-bearing and sensitive-field tails may
be dropped to avoid guessing the end of an unquoted value. Stack frames,
exception class names, standard leading timestamps and Windows error codes are
preserved where they do not contain a matching personal detail.

Text is processed as strict UTF-8 with bounded lines and regex timeouts. Invalid
text, private-key blocks and ambiguous escaped-quote or multiline credentials cause that file to
be omitted, with a visibly partial result. A filter setup or archive-write failure
never falls back to a full archive. Cancellation leaves an existing destination
untouched. Neither mode uploads anything.

**Filtering is not a guarantee of anonymity.** Arbitrary names, message bodies,
unlabelled identifiers and unrecognized encodings can remain in application
text. Review the resulting files before publishing. The dialog and archive say
this explicitly. For exact local ACL/SID diagnosis, use a full archive privately;
the filtered archive deliberately omits that evidence.

### Full archive collection reports

`collection.txt` records collection time and desktop-side failures;
`protected/collection.tsv` records each protected source and its Win32 result.
Missing, locked or unsupported entries produce a visibly incomplete archive,
with successfully collected files retained. UAC/file-picker cancellation does
not produce an archive. Log data is streamed to files, not through the bounded
CLI reply, so large logs are not truncated to the protocol's 4 MiB limit.

CLI: `gesher-app logs-location` prints the active protected log directory;
`gesher-app export-logs <new-directory>` collects protected logs and a report
into a new desktop-owned directory. Export requires administrator consent and
returns a nonzero status on partial collection; inspect `collection.tsv` and
retain the successful files in that case. Export also writes
`protected/root-security.txt`: a bounded snapshot of the top-level protected
container's attributes and owner/DACL SDDL. It does not collect SACLs or private
application data and does not change any permissions. A failed snapshot is
recorded in `collection.tsv` and makes the export visibly partial.

### Repair an Explorer-added protected-container grant

Opening `C:\ProgramData\Gesher Protected Android` in Explorer and choosing
**Continue** can add an inheritable full-control ACE for the desktop user. The
protected runtime correctly rejects that changed trust boundary, reporting
a `data.protected-parent` stage with `win32=5`. New diagnostics distinguish
`data.protected-parent.validate` (directory/owner/DACL trust validation) from
`data.protected-parent.grant` (adding the exact runtime traversal grant). Export
diagnostics rather than opening protected log directories through Explorer.

For this specific accidental grant, close Gesher/Explorer windows and open
Windows PowerShell **as administrator**, then invoke the installed helper with
the original desktop user's exact SID from a **full, private** diagnostics ACL report:

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$env:LOCALAPPDATA\Programs\Gesher\gesher-repair-protected-permissions.ps1" -DesktopSid 'S-1-5-21-REPLACE-WITH-THE-REPORTED-DESKTOP-SID'
```

Use the actual installation directory when it differs. When UAC uses a different
administrator account, keep the affected desktop user's SID; do not substitute
the administrator's SID. `-ExecutionPolicy Bypass` applies to this process only;
it does not change the machine or user execution policy.

The helper pins the local ProgramData path and protected container, rejects
reparse points, and accepts only a SYSTEM-owned protected DACL with the exact
reported Explorer grant and the expected SYSTEM, Administrators, runtime and
AppContainer grants. It flushes a create-new, administrator-protected DACL backup
inside the protected container, using a root-relative native create on the held
directory handle with reparse refusal, before removing that **one ACE**. The resulting
DACL is verified on the same held directory object. Owner, SACL, all other ACEs,
application files and descendant DACLs remain unchanged. The protected
inheritance boundary is preserved; Windows may normalize the DACL's
`AUTO_INHERITED` bookkeeping flag. The native startup trust check stays strict;
this is an explicit repair, never an automatic bypass.

The command prints the backup location and only reports the container repair.
It does not certify the integrity of data previously exposed through altered
permissions, repair other directories, or promise that Android will start. If
another startup failure remains, export diagnostics again. Unknown trustees,
different grants/ownership, or a DACL change observed before mutation, cause
refusal rather than a reset. The before/after checks do not provide an atomic
compare-and-swap against another process already holding `WRITE_DAC`; stop other
administrative permission changes while running this explicit repair.
Do not apply a recursive ACL reset or delete application data to address this
error. Keep the backup for administrator investigation; restoring an insecure
DACL is not part of this helper.

### Private-directory startup reason codes

A protected startup failure while checking a private directory now records
`private_directory_reason=<code>` beside its fixed `stage` and Windows error.
The code is a closed literal such as `open`, `owner_untrusted`,
`ace_desktop_user`, `ace_capability` or `owner_normalize_set`; it contains no
path, SID, account name or security descriptor. The desktop-owner and profile
root stages distinguish validation from the later grant operation.

These diagnostics describe the operation that failed. They do not establish
who changed a directory, repair an ACL, change a validation decision or resolve
the underlying startup failure. The reason remains available in the filtered
export. A full export is not needed to share this fixed code.
