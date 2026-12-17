# 0099: NFC reader mode over the PC's contactless smart-card reader (devices track)

Status: proposed, 2026-12-14; revised the same day after a test on real hardware showed
that reader names mislead and that transit cards present a T=0 ATR; revised 2026-12-15 with
phases 2 and 3 implemented and, on one laptop with a Calypso transit card and its app, run
end to end (see "Verification"); revised 2026-12-16 with the maintainer's decision on open
questions 1 and 7 (only the user's explicit marking counts a reader as NFC); revised
2026-12-17 with the Control Center's offer and Settings > Device section that write the
marking on the user's choice (see "Marking a reader in the Control Center"). Phase 1 (the
PC/SC layer) is in `compat/devices/nfc/`; phase 2 (framework classes, the unprotected
runtime, foreground dispatch) and phase 3 (the protected-runtime broker) are linked into the
runtime. Open questions 2 to 6 below still need a maintainer decision; where the
implementation had to choose, it says so ("Chosen pending the maintainer"). Without a reader
the user marked as NFC, `NfcAdapter.getDefaultAdapter` stays `null` and no
`android.hardware.nfc` is reported, as before.

## Context

Gesher has no NFC service. `android.nfc.NfcAdapter` is a compatibility class whose
`getDefaultAdapter` returns `null`, Android's no-hardware answer, `NfcFrameworkInitializer`
registers nothing, `Tag` cannot be constructed, and `docs/system-features.md` lists
`android.hardware.nfc*` as not reported. The NDEF data classes are AOSP's own
(`docs/research/ndef-data-contracts-2026-11-13.md`).

Applications that read contactless cards cannot run their main operation. A user-reported
case is an Israeli public-transport top-up app (Rav-Kav Online): its Cordova plugin asks
`isNfcEnabled` right after start and the app then reports that no NFC component exists.
The app's logs show nothing after that question, so what it uses next (reader mode or
foreground dispatch, which tag technologies) is not observed. Its cards are Calypso transit
cards, which Android apps reach through `IsoDep`. That is the minimum this record targets;
the app itself still has to be observed once an adapter exists.

What Windows offers:

- **PC/SC (`winscard.dll`, the Smart Card service).** Contactless readers, both USB CCID
  readers and laptop NFC controllers, present a card in the field as a smart card. PC/SC
  Part 3 defines how for most cards: the reader builds an ATR
  (`3B 8n 80 01 <historical bytes> TCK`; storage cards carry RID `A0 00 00 03 06` with a
  standard and card-name byte), answers the `FF CA 00 00 00` GET DATA pseudo-APDU with the
  UID (PUPI for Type B), and exchanges ISO/IEC 7816-4 APDUs with ISO-DEP cards over
  `SCardTransmit`. `SCardGetStatusChange` reports a reader's state and the ATR of a card
  present without connecting to it.
- **`Windows.Devices.SmartCards` (WinRT).** The same readers, plus `SmartCardReader.Kind`
  (`Nfc` for NFC class-extension readers) and `SmartCardConnection.TransmitAsync`. It needs
  the `sharedUserCertificates` capability in an AppContainer and adds nothing for
  transceive.
- **`Windows.Networking.Proximity` (ProximityDevice).** NDEF publish/subscribe between
  devices and NDEF tag messages. It exposes neither a tag's UID nor APDU exchange, so it
  cannot back reader mode or `IsoDep`; at most it could later back NDEF-only paths. Not used.

What a real PC showed (read-only: `SCardListReaders`, `SCardGetStatusChange` and the WinRT
reader enumeration; no connection to the card). A laptop whose security chip exposes a
single PC/SC reader named "Broadcom Corp Contacted SmartCard 0", which WinRT reports as
`Kind == Generic`, not `Nfc`, is nevertheless the laptop's contactless interface: with a
Calypso transit card on the palm rest the reader is `PRESENT` and reports a 19-byte ATR
`3B 6F 00 00 80 5A ...` (T=0 only, TB1 and TC1, 15 historical bytes: category `80`, the
compact-TLV object `5A` with ten bytes of Calypso startup information, status `82 90 00`),
and the transport operator's website reads the card through it. Neither the reader's name
nor WinRT says the reader is contactless, and the card's ATR is not PC/SC Part 3's.

Other PCs have no NFC reader Windows can use, or one that is off in firmware setup.
CONTRIBUTING.md requires that such a PC keeps Android's no-NFC behaviour.

## Decision

### Which readers are the PC's NFC readers

*Decided by the maintainer (2026-12-16, PR #882; CONTRIBUTING.md):* reporting
`android.hardware.nfc` and giving an app NFC access never follow from a name match on the
PC/SC reader, or from any other signal Gesher reads by itself: they need the user's explicit
approval first. Only a genuinely contactless reader counts as the PC's equivalent of a
phone's NFC; a contact-only smart-card reader must not be reported as NFC.

An NFC adapter exists only while Windows exposes a reader the user marked as the PC's
contactless reader (`ClassifyReader`). The marking, by exact PC/SC reader name, is that
approval: a `+NAME` line in the `nfc-readers` file in the desktop Gesher directory, which
the user writes (docs/devices.md). A `-NAME` line marks a reader as not NFC and wins over a
`+NAME` line for the same reader. Like choosing a real camera or describing its mounting,
the user describes real hardware, and the user must mark only a contactless reader. The
user writes the file by hand or through the Control Center, which writes a line only for
the button the user chose (see "Marking a reader in the Control Center"); no command writes
it.

Nothing else counts a reader, because nothing else Gesher can read is reliable:

- **The reader's name** (`HasContactlessName`: "Contactless", "PICC", "NFC", "CL", not
  "SAM") misleads in both directions: the test laptop's contactless interface is named
  "Broadcom Corp Contacted SmartCard 0". It is kept only as a hint the diagnostics show the
  user (`ObserveReaders`' `name_hint`, `nfc_reader_probe`); it never classifies a reader.
- **WinRT `SmartCardReader.Kind`** reports `Generic`, not `Nfc`, for that same contactless
  interface. Not used.
- **`SCardGetAttrib`** (vendor name, IFD type) needs a connection and has no standard
  "contactless" attribute; diagnostic only.
- **A card's ATR** exists only while a card lies on the reader, so it cannot decide at
  start, when system features are computed, and an adapter that appeared only with a card
  would answer `isEnabled()` wrongly for apps that check before the user presents the card
  (Rav-Kav Online asks at start). A PC/SC Part 3 ATR is built only by contactless readers,
  but a Calypso-form ATR is presented by contact slots too (dual-interface cards).

So Gesher has no reliable signal that refuses a contact-only reader the user marked, and
does not invent one: the user's marking of a contactless reader is the approval, and the
documentation says that a contact-only reader must not be marked. The Control Center uses
a read-only observation (`SCardListReaders` and `SCardGetStatusChange`, no connection) to
suggest a marking, but only the user's confirmation marks the reader.

### Marking a reader in the Control Center

*Implemented 2026-12-17 (maintainer request in PR #882).* The Control Center
(`tools/package/gesher-panel-nfc.ps1`) never marks a reader by itself:

- **Observation.** It lists the PC/SC readers and, for a card already in a reader, the ATR
  the Smart Card service reports in the reader's state (`Gesher.PanelSmartCardReaders` in
  `gesher-panel-native.ps1`: `SCardListReaders`, then `SCardGetStatusChange` with
  `SCARD_STATE_UNAWARE` and no wait). It never connects to a card, powers it or sends it
  anything. A stopped Smart Card service or no reader is no reader.
- **The hint.** A reader looks contactless when its name has the words `HasContactlessName`
  looks for, or the card on it has a PC/SC Part 3 ATR (`3B 8n 80 01`, n historical bytes,
  TCK), which only contactless readers build. A Calypso-form ATR is not a hint (contact
  slots present it too). The hint only chooses what to offer and is shown as a guess.
- **The offer.** Once per Control Center start, two seconds after the window appears and
  only while the window is active with no other dialog, file picker or App info open (else
  it tries again every two seconds), the first reader Windows lists that the
  `nfc-readers` file does not mention (neither `+` nor `-`) and that looks contactless is
  offered in a dialog: the reader's name, that the hint is only a guess, what NFC is used
  for, and that only a contactless reader may be marked, never a contact reader into which a
  chip or ID card is inserted. "Use as NFC reader" writes `+NAME`; "Not NFC" writes `-NAME`,
  so the reader is not offered again; "Not now" (the default button, also Escape) writes
  nothing, and the reader may be offered at the next start. A reader is offered only when
  "Not NFC" could be saved. A marking saved from the offer refreshes Settings > Device if it
  is open.
- **Changing it later.** Settings > Device lists the readers with the marking that counts for
  each ("The PC's NFC reader", "Not NFC", "Not marked") and a Change button that opens the
  same dialog, with the current marking. A file that cannot be read reliably (over 4096 bytes,
  counting each character past U+FFFF as 6 bytes since the Java route hands the markings to
  `ParseReaderMarkings` as JNI's modified UTF-8, whose 4096-byte cut is the strictest of the
  routes; not UTF-8; a control character other than a line end; a link or folder; or a file
  that could not be opened) may be read differently by different parts of Gesher, so the
  readers show "Unknown", Change is off, and nothing is
  offered or written.
- **Writing.** Only that reader's entries change: each `+NAME`/`-NAME` entry for it (also
  between `|` on a shared line) is removed and one line takes the place of the first (what
  shared its line stays before or after it, as it was), or is added at the end. Every other
  line, comment and entry, their order, the line ends and a byte order mark stay; the new line
  ends as the file does (CRLF when it has one) and no CR or LF is left alone. Names are
  compared exactly, as `ClassifyReader` does. The panel refuses rather than cuts: a name an
  entry cannot carry exactly in both runtimes (`|`, a control character, trailing spaces or
  tabs, a character past U+FFFF or a lone surrogate, since `nfc_jni.cc` takes the markings as
  JNI's modified UTF-8 and `pcsc_win.cc` the names as UTF-8), a file that cannot be read
  reliably, a result past 4096 bytes (counted as above) or 16 entries, or a result in which
  any other reader's marking, as `ParseReaderMarkings` counts the first 16 entries, would
  change (removing a reader's extra entries moves later entries into the counted ones). It
  writes a sibling and moves it into place, reads the file back, and reports the marking only
  when the file now marks the reader as chosen; otherwise it says that the marking was not
  saved and why.
- **Effect.** As for a hand-written marking, at the device's next start.

A reader without a marking is not classified, whatever its name or the card on it, and
Android apps see no adapter (`null`, no `android.hardware.nfc`). Gesher does not guess.

### Which cards are tags

The ATR the Smart Card service reports before any connection decides whether Gesher powers
the card at all (`ParseAtr`, interface bytes parsed per ISO/IEC 7816-3, TCK checked when
present):

- **PC/SC Part 3 ISO/IEC 14443-4 ATR** (T=1): an ISO-DEP tag, Android's `IsoDep`.
- **Calypso-form ATR**: TS `3B`, any interface bytes, historical bytes `80`, then
  compact-TLV objects that fill them exactly, the first being `5A` (ten bytes of Calypso
  startup information). Readers present Calypso transit cards so, over T=0 or T=1. The card
  answers ISO/IEC 7816-4 APDUs, so it is an `IsoDep` tag too. `NfcB` is not reported: the
  ATR does not say whether the card answered over ISO/IEC 14443 Type B or the older
  Innovatron (B') protocol, and Gesher has no ATQB to give `NfcB`. `getHistoricalBytes`
  and `getHiLayerResponse` return `null`: the ATR's bytes are neither an ATS nor an ATTRIB
  answer. Calypso applications read the startup information from SELECT's answer, as on
  Android.
- **Not delivered, never connected:** PC/SC Part 3 storage cards (MIFARE Classic and
  Ultralight, FeliCa, ISO 15693: Android's `NfcA`/`MifareClassic`/`NfcF`/`NfcV` need raw
  frames that PC/SC readers expose only through vendor-specific commands), any other ATR
  (a contact card, or an unknown one), a reader that reports no ATR. The ATR read after
  connecting is checked again; a mismatch leaves the card untouched.

Discovery sends nothing to the card. Connecting powers it, as entering a phone's field does;
the only command is the reader's GET DATA for the UID, sent to ISO-DEP cards only: a
Calypso-form card is sent nothing and its tag has no id, because the reader that presents
it by its own ATR may pass the class FF command on to the card, where it failed
(`SCARD_E_COMM_DATA_LOST`) and, on a real Rav-Kav in a laptop's reader, the application's
SELECT and READ RECORD that followed were all answered `6D00` (a Windows local reader
software reads the same card through the same reader). When the reader does not answer
GET DATA, the tag's id is empty rather than invented. A card is
delivered once per arrival (the reader's insertion count tells a swapped card from the same
one) and again only after it leaves and returns.

A SELECT by AID is answered by Android's IsoDep with whatever the card returns (a Calypso
card answers with its FCI). The reader the Rav-Kav card was tried on presents it as T=0 and
answers the SELECT, with or without Le, with the status word alone (`9000`, no data) and keeps
the FCI for a GET RESPONSE; the Rav-Kav application then read the card's serial number and
startup information from an FCI that was empty and failed in its own parser
(`ArrayIndexOutOfBoundsException`, length 0, after all records were read). A probe run on that
card (`nfc_reader_probe --select-aid ... --fci-experiment`) showed the sequence: SELECT ->
`9000`; GET RESPONSE Le 00 -> `6C24`; GET RESPONSE Le 24 -> 36 bytes and `9000`. So when a
SELECT (case 3 or 4, P2 not `0C`) is answered with `9000` and no data, Gesher asks GET RESPONSE
(in the command's class, Le 00, then the length a `6Cxx` names) and returns that answer when it
brings data. A card with nothing pending answers GET RESPONSE with an error and the SELECT's
`9000` is returned as it was; GET RESPONSE only reads.

### Transceive

The application's APDU goes to the card and the card's answer, data and status word, comes
back:

- **T=1** (ISO-DEP readers): the APDU and the answer pass unchanged.
- **T=0** (the Calypso reader above): the APDU travels as ISO/IEC 7816-3 (12.2) carries
  short APDUs over T=0. Case 1 is sent with P3 `00`; case 3 unchanged; case 4 without its Le,
  and when the card answers `61xx` Gesher fetches the answer with GET RESPONSE
  (`<CLA> C0 00 00 xx`, in the command's own class so a logical channel or Calypso's class
  `94` is kept), repeating while the card says `61xx` (at most 256 exchanges and 64 KiB);
  case 2 answered `6Cxx` is sent again with Le `xx`. An answer shorter than SW1 SW2, at any
  of these exchanges, fails the transceive (`SCARD_E_COMM_DATA_LOST`, an `IOException`); no
  data or status word is made up for it. The application receives the
  assembled data and the card's final status word, the same APDU-level result an Android
  phone's ISO-DEP link gives. Extended-length APDUs cannot travel over T=0 and are refused.
  A case 4 answered with a warning (`62xx`/`63xx`) is returned as the card gave it, without
  the GET RESPONSE ISO/IEC 7816-3 then allows. Calypso defines GET RESPONSE for its T=0
  contact interface; whether a top-up's secure session behaves the same through this
  reader is not yet verified.
- Commands with class byte `FF` are refused, not forwarded: PC/SC readers execute that
  class themselves (load keys, change configuration, send raw frames), while `IsoDep`
  addresses the tag. APDUs longer than 261 bytes are refused, and
  `isExtendedLengthApduSupported` stays false, because PC/SC has no portable way to learn a
  reader's limit. Reader control codes (`SCardControl`) are never reachable from an app.
- **Coexistence with the Smart Card service's other clients.** On the laptop above the
  reader is `INUSE` whenever a card is present, without any browser open: Windows'
  Certificate Propagation service and the vendor's security-chip services connect to
  every card in shared mode. An exclusive connection is then refused
  (`SCARD_E_SHARING_VIOLATION`) for as long as they hold theirs, so an Android app would
  never get a tag. `TagReader` therefore has two modes (`Share`):
  - **Exclusive** (no other client): no other process can reach the card while the app
    holds the tag; the card is reset on release.
  - **Shared**: Gesher connects with `SCARD_SHARE_SHARED`; every command sequence runs in
    one `SCardBeginTransaction`/`SCardEndTransaction(SCARD_LEAVE_CARD)` (discovery's GET
    DATA; each transceive together with the T=0 GET RESPONSE exchanges that carry its
    answer), so no other client's command falls inside an APDU; and the card is released
    with `SCARD_LEAVE_CARD`, never reset, because the other clients use it too.
  Between two of the app's APDUs another client may still send commands (for example
  select another application), which can break a multi-APDU session such as a secure
  session; Windows ends a transaction that stays idle, so one transaction cannot span an
  app's whole session. A card reset by another client surfaces as a lost tag. Discovery in
  exclusive mode retries every 100 ms without sending anything while another process holds
  the card. *Chosen pending the maintainer (open question 6):* the runtime's sessions
  connect exclusively first and, when that is refused with `SCARD_E_SHARING_VIOLATION`,
  shared (`TagReader`'s `shared_fallback`); the tag then follows the shared rules. A card
  someone holds exclusively refuses both, and is tried again 100 ms later.
- **The card is reset when an exclusively held tag is released** (the app disables reader
  mode, its activity pauses, or it releases the tag), so a selected application or an
  authenticated secure session never outlives the app that set it up. Another app on the
  same card starts from a fresh card, as it would after the card left a phone's field.
  A shared card is left as it is (see above).

The PC/SC calls sit behind a `Backend` interface (`compat/devices/nfc/pcsc.h`). The only
production backend is `WinScardBackend()` (`pcsc_win.cc`). Tests define their own backend
inside the test executable; unlike the Bluetooth and camera test backends, no fake PC/SC
backend is linked into Gesher or selectable by an environment variable, so ordinary apps
can never see a synthetic reader or tag.

### Where PC/SC is called: the broker boundary

`SCardEstablishContext` runs in the desktop user's Windows session and identity: the
readers, and any card the user presents, belong to that user, and an AppContainer cannot be
expected to reach the Smart Card service (it is not granted to Gesher's AppContainers and
this must not be widened).

- **Unprotected runtime (the desktop user's own process).** The app process calls PC/SC
  itself, as the unprotected camera calls Media Foundation.
- **AppContainer and protected runtime (v0.4).** The app process never calls PC/SC. It asks
  binderd over a new binder-wire opcode, as `OpenCamera` does. binderd authenticates the
  peer (`AuthenticateBroker`, role `kApplication`) and asks system_server's policy over the
  capture-policy channel with the uid and installation taken from the authenticated peer.
  The device work runs in the closed WTS-user host that already serves the camera and
  microphone (`desktop_media_host.cc`, launched by the authority's `LaunchDesktopMedia` as
  the desktop user), as a new `desktop_media_wire::Kind::kNfc` with `Check::kNfcStart`,
  `kNfcCheck` and `kNfcFinish`. The host gets only its data and policy pipes, re-checks the
  policy while a tag is held (as `ServeBrokeredCamera` does every 50 ms) and resets the card
  when the policy no longer allows it.
- **The wire carries only the reader-mode operations:** start/stop polling with the
  requested technology flags, a discovered tag (id, ATR-derived properties, an opaque tag
  serial), transceive (serial, APDU) and its answer or error, presence, release. It never
  carries reader names chosen by the app, `SCardControl`, CLA `FF` APDUs or a raw
  `SCARDHANDLE`.
- **As implemented:** `binder_wire.h` op `kNfc` (40, guests only) and
  `binder_endpoint::OpenNfc`; `binderd.cc` `ServeNfc` (application role, one session per
  process, at most 16) asks `capture_policy::Kind::kNfcStart`/`kNfcCheck`/`kNfcFinish`
  (`kCameraReset`, sent when the policy channel closes, ends NFC sessions too) and relays to
  the host as `desktop_media_wire::Kind::kNfc` (8) with `Check::kNfcStart`/`kNfcCheck`/
  `kNfcFinish`. The authority's `LaunchDesktopMedia` accepts that kind only without
  info-only, owner, label or volume controls, and gives the host, as its last argument, the
  user's markings it reads from the desktop resources snapshot (`nfc-readers`, published
  beside `camera-rear`), so neither the app nor the broker names a reader. The host
  (`ServeBrokeredNfc`, `brokered_nfc.cc`) asks the policy before every command and every
  50 ms while idle; a refusal ends the session and the card is released (reset when held
  exclusively). binderd links no Smart Card code (its imports are a fixed, reviewed set), so
  without the protected desktop host the session is refused. In system_server `ProtectedNfcPolicy` allows a
  session for the uid's current installation while it holds `android.permission.NFC` and
  the top resumed activity (`topResumedUid`) in the foreground Windows process
  (`ownsForegroundProcess`). *Revised 2026-12-15:* the private system server's AppContainer
  cannot open the app's process (`WindowsHost.foregroundProcess` is null there), so the
  Windows foreground check moved to the desktop host: binderd passes the authenticated
  process id as the request's `owner` (it holds the process handle, so the id cannot be
  reused), and the host requires `GetForegroundWindow` to belong to it at start and on
  every check (refusal 0x80040A09); the policy keeps the permission, installation and top
  resumed activity. *Revised again 2026-12-15* after the installed runtime's log showed
  reads cut mid-way (`transceive failed: 0x80070005`, or `Reader mode interrupted:
  0x8007006d` five seconds after `readRecords`, the host having ended the session without
  answering the waiting command) and every restart refused with 0x80040A09: the start still
  needs the foreground (the app's window or one it owns), but the broker applies the rule
  during the session with two allowances (`BrokerPolicy`): a moment without it shorter
  than 1 s is ignored, and a tag the app holds may be finished for 15 s after the
  foreground was last seen; no new tag is delivered without it. A session the policy ends
  while a command waits answers that command with the reason code, so the app's log says
  why. The cohost permission host routes non-microphone kinds to the
  camera policy, which refuses the NFC kinds: NFC is unavailable there.
- **The system server's feature (revised 2026-12-15 after the installed protected runtime
  logged `nfc: listing PC/SC readers failed: 0x00000005`).** The private system server's
  service identity may not use the Smart Card service, so it no longer lists readers
  itself: `binder_endpoint::OpenNfcReaderQuery` sends `kNfc` with the info flag, binderd
  accepts that only from the system-server role and relays it to the host as `Kind::kNfc`
  with `info_only`, and the host answers `ServeBrokeredReaderCount`: the number of readers
  the user's markings count as NFC (at most 64), nothing else, connecting no card.
  `WindowsNfc.readerCount` takes that count in the private system server, asks winscard in
  the desktop user's own processes, and answers -1 (unknown) in an application process,
  which never calls PC/SC. When the markings it read mark no reader as NFC (the default),
  it answers 0 and asks neither PC/SC nor the host: the private system server reads the
  `nfc-readers` file of the same desktop resources snapshot the host is started with, so
  the start of a PC whose user marked no reader does not wait for the host.

### Framework surface (phase 2)

Replacing the compatibility classes in `app/java/android/nfc/`:

- `NfcFrameworkInitializer` moves from `app/compat-java` to `app/java` and registers
  `Context.NFC_SERVICE` → `NfcManager`, as `BluetoothFrameworkInitializer` does.
- `NfcAdapter.getDefaultAdapter(Context)` returns an adapter only when
  `PackageManager.hasSystemFeature(FEATURE_NFC)`, which is reported only while a
  contactless reader is present at system_server start (as Bluetooth and camera features
  are probed once); otherwise `null`, unchanged. `isEnabled()` is true while that reader is
  present and the Smart Card service answers; there is no Gesher switch to turn it on, so
  `ACTION_NFC_SETTINGS` stays unresolved (ADR 0087).
- `enableReaderMode(activity, callback, flags, extras)` / `disableReaderMode(activity)`:
  per-activity, active only while that activity is resumed and Gesher's window is in the
  foreground (`ActivityTaskManagerService.topResumedUid`/`ownsForegroundProcess`),
  suspended on pause and resumed on resume, as Android's `NfcActivityManager` does. Polling
  runs only while some activity of the app holds reader mode. `FLAG_READER_NFC_A` or
  `FLAG_READER_NFC_B` must be requested; tags are delivered on a binder thread, as on
  Android. `FLAG_READER_NO_PLATFORM_SOUNDS` is accepted (Gesher plays none).
- `Tag`: a real `getId()` (possibly empty, see above), `getTechList()` =
  `{"android.nfc.tech.IsoDep"}` in phase 2,
  parcelable within the app's process (its parcel names a tag serial that only the
  process's own NFC client resolves).
- `android.nfc.tech.TagTechnology`, `BasicTagTechnology` and `IsoDep` (`get`, `connect`,
  `close`, `isConnected`, `transceive`, `getMaxTransceiveLength` = 261,
  `setTimeout`/`getTimeout`, `getHistoricalBytes`, `getHiLayerResponse`,
  `isExtendedLengthApduSupported` = false). `TagLostException` when the card left.
- `enableForegroundDispatch` (phase 3): `ACTION_TECH_DISCOVERED`/`ACTION_TAG_DISCOVERED`
  delivered to the resumed activity's `PendingIntent` with `EXTRA_TAG` and `EXTRA_ID`.
  Manifest tag dispatch to non-running apps, Android Beam, HCE (`CardEmulation`), NFC-F/V,
  MIFARE and `Ndef` stay unsupported until separately decided.

Whether a Type A or Type B card is in the field is not portable PC/SC information: the ATR
of an ISO-DEP card does not say. Phase 2 therefore reports `IsoDep` without `NfcA`/`NfcB`
rather than guessing; for a PC/SC Part 3 ISO-DEP card `getHistoricalBytes` returns the ATR's
historical bytes, for a Calypso-form card `null` (open question 3).

**As implemented (phase 2):** `NfcHost` (hidden) holds the per-activity reader-mode and
foreground-dispatch state and polls only for the resumed activity that wants tags; after a
tag is delivered it checks only that the card is present (`EXTRA_READER_PRESENCE_CHECK_DELAY`,
Android's 125 ms when absent) and polls again once it left. Foreground dispatch is
implemented now (phase 3 in the plan above): `enableForegroundDispatch` needs a resumed
activity, ends when it pauses, and sends `ACTION_TECH_DISCOVERED` when a tech list matches,
else `ACTION_TAG_DISCOVERED` when the filters accept it (or none was given), with
`EXTRA_TAG` and `EXTRA_ID`; no NDEF message is ever found, so `ACTION_NDEF_DISCOVERED` is
not sent. `isEnabled()` in an AppContainer app, which cannot ask the Smart Card service, is
true whenever the adapter exists (the reader found at the device's start); a reader removed
while such an app runs is noticed only when its session finds no reader.
`ACTION_ADAPTER_STATE_CHANGED` is not broadcast yet. `IsoDep.setTimeout` is recorded for
`getTimeout` (0 until set) and imposes no limit: PC/SC has no portable bound for one
exchange, and the reader applies the card's own frame waiting time. The marking is the
`nfc-readers` file in the desktop Gesher directory ("+NAME" / "-NAME" lines, exact PC/SC
names, at most 16 entries and 4 KiB), which the user writes by hand or through the
Control Center ("Marking a reader in the Control Center"), passed by gesher-app as
`GESHER_NFC_READERS`. Only the marking counts a reader (see "Which readers are the PC's NFC readers").

### Permissions, consent and lifecycle

- `enableReaderMode`, `enableForegroundDispatch` and every tag operation require
  `android.permission.NFC` (a normal permission granted when declared, as on Android),
  checked in system_server for the authenticated uid (`checkUidPermission`), in the policy
  call that starts polling and again on every brokered check.
- Polling and tag access are foreground-only: the policy allows them only while the app
  holds the top resumed activity; leaving the foreground stops polling and releases (resets)
  any held card.
- Only one app polls at a time (the top resumed one); a card is connected exclusively by
  the app that received it.
- Nothing is logged about card contents; diagnostics record only reader names,
  classification and status codes.

### Honesty and failures

- No reader marked by the user: `getDefaultAdapter` is `null`, no NFC feature, whatever its
  name or the card on it. A marked reader removed while an app runs: in the unprotected
  runtime `isEnabled()` becomes false (it asks the Smart Card service); in an AppContainer
  the removal is noticed only when the session finds no reader, and
  `ACTION_ADAPTER_STATE_CHANGED` is not broadcast yet (see "As implemented (phase 2)").
- Smart Card service not running (`SCARD_E_NO_SERVICE`, `SCARD_E_SERVICE_STOPPED`): Windows
  stops it while the PC has no reader, so this counts as no reader, as
  `SCARD_E_NO_READERS_AVAILABLE` does, in the direct listing and in the desktop host's count
  alike. Any other failure (the service denied): the count is unknown and the adapter is not
  reported; nothing is faked.
- A card Gesher cannot present (storage, Type F/V, unresponsive) is not delivered at all,
  rather than delivered with technologies it does not have.
- Transceive failures surface as `IOException`/`TagLostException`, never as an invented
  status word.

## Alternatives considered

- **Windows.Networking.Proximity.** No UID, no APDUs: cannot back reader mode or IsoDep.
- **Calling PC/SC from the AppContainer.** Would need the Smart Card service opened to
  every app container, and gives an app every reader and `SCardControl`. Rejected.
- **Counting every PC/SC reader as NFC.** A contact slot would appear as NFC hardware.
  Rejected (CONTRIBUTING.md, honest capabilities).
- **Trusting reader names, in either direction.** The test PC's contactless interface is
  named "Contacted SmartCard". Counting a reader whose name looks contactless was the first
  implementation; the maintainer decided that no name match may report NFC without the
  user's approval. Names are a diagnostic hint only.
- **An adapter while a contactless-card ATR is present.** The adapter would come and go
  with the card, and `isEnabled()` would be false when apps ask before the card is
  presented, and it would count a reader without the user's approval. Rejected; the ATR
  may at most help propose a marking the user confirms.
- **Passing T=0's `61xx`/`6Cxx` to the application.** Android apps written for an ISO-DEP
  link expect the whole answer of a case 4 APDU; `61xx` is a T=0 transport detail that
  ISO/IEC 7816-3 resolves below the APDU layer. Rejected (open question 4).
- **A fake PC/SC backend selectable by an environment variable**, as Bluetooth has. Kept
  out of production binaries; tests own their backend.
- **Guessing NfcA/NfcB from the ATR length.** Type A ATS historical bytes can have any
  length, including Type B's eight. Rejected.

## Consequences

- On a PC with a contactless PC/SC reader the user marked (USB, or a laptop's NFC
  interface), apps using reader mode with `IsoDep` can exchange APDUs with ISO-DEP and
  Calypso cards through it.
- Every contactless reader needs the user's marking before apps see an adapter, whatever
  its name.
- On a PC without one, nothing changes for applications.
- Apps that need `NfcA`/`NfcB` objects, MIFARE, NDEF tags, foreground dispatch (until
  phase 3) or card emulation still find those unavailable.
- The desktop media host gains an NFC kind; its policy and audit surface grow accordingly.

## Phases

1. **Done:** `compat/devices/nfc/pcsc.h`, `pcsc_win.cc`, `nfc_reader.h/.cc`
   (`ClassifyReader` with a `ReaderPolicy` of markings, `ObserveReaders`, ISO-DEP and
   Calypso tags, T=0 APDU transport, exclusive and shared connections); `tests/native/nfc_reader_test.cc` (CI native shard);
   `tests/native/nfc_reader_probe.cc` (manual developer tool; `--reader-is-nfc` stands in
   for the user's marking, `--shared` selects the shared mode).
2. **Implemented, not yet CI-verified.** Framework and unprotected runtime: `compat/devices/nfc/nfc_jni.cc` (natives
   `nativeReaders`, `nativeStart`, `nativeNextTag`, `nativeTransceive`, `nativePresent`,
   `nativeRelease`, `nativeCancel`, registered from `devices_jni.cc`'s
   `register_gesher_devices`); add the sources to `framework_runtime` in
   `devices.cmake` and link `winscard`; `app/java/com/gesher/server/WindowsNfc.java`
   (natives); `NfcAdapter`, `NfcManager`, `Tag`, `TagLostException`, `tech/TagTechnology`,
   `tech/BasicTagTechnology`, `tech/IsoDep`; `NfcFrameworkInitializer` moved to `app/java`;
   `PackageManagerService.addNfcFeatures` (feature `android.hardware.nfc` only, at start,
   from the same classification and the stored markings); the user's marking (the
   `nfc-readers` file, written by hand or by the Control Center's offer and Settings >
   Device section on the user's choice: `gesher-panel-nfc.ps1`,
   `tests/windows/shell/NfcReaderMarkingChecks.ps1`);
   `docs/system-features.md` (move the row to Reported), `docs/devices.md`;
   `tests/dex-services/gesher/services/NdefDataContractTest.java` hardware contracts
   updated (null adapter without a reader) and a new `NfcReaderModeContractTest` over a
   test-only Java backend; `PackageServiceQueriesTest` keeps `FEATURE_NFC` in its
   never-claimed list only when the probe finds no contactless reader (CI runners have
   none).
3. **Implemented, not yet CI-verified.** Protected runtime: `binder_wire.h` opcode, `binder.cc` `OpenNfc`, `binderd.cc`
   `ServeNfc` (→ `ServeDesktopMedia`), `desktop_media_wire.h` `Kind::kNfc` and `Check`
   values, `desktop_media_host.cc` branch calling a new `ServeBrokeredNfc`
   (`compat/devices/nfc/brokered_nfc.cc`, `#ifdef GESHER_NFC_BROKER_HOST`),
   `ProtectedNfcPolicy.java` (permission, foreground, installation) wired in
   `Services.create` next to `ProtectedCameraPolicy`; `desktop_media_host_test` cases for the
   new kind; foreground dispatch.
4. **Later, each separately decided:** NfcA/NfcB properties, Type 4 NDEF (read-only
   `Ndef` over ISO-DEP), MIFARE/storage cards for readers with a known command set.

## Verification

Phase 1: `nfc_reader_test` (119 checks: reader names and markings, ATR parsing for PC/SC
Part 3 and Calypso forms, APDU cases, read-only observation, discovery, once-per-arrival
delivery, reader arrival and removal, cancel, unmarked readers and non-deliverable cards
never connected, T=1 forwarding, T=0 case 1-4 transport with GET RESPONSE and `6Cxx`, CLA
`FF`/length/extended refusal, lost tags, reset on release, shared connections beside other
clients with balanced transactions and no reset), built with MSVC; eleven separate mutations
(Le kept on T=0 case 4, no GET RESPONSE, no pre-connect gate, GET RESPONSE in class `00`,
markings ignored, CLA `FF` forwarded, no `6Cxx` retry, a shared card reset on release, no
transaction around a transceive or around discovery, shared mode ignored) each fail it.

On the laptop described above, `nfc_reader_probe` (read-only) classifies the reader as not
NFC without a marking and as NFC with `--reader-is-nfc`, and identifies the card present as
a Calypso-form ATR of 19 bytes, connecting to nothing. The reader stays `INUSE` while a card
is present even with no browser open: the processes using PC/SC there are Windows'
Certificate Propagation service and the security chip vendor's services, which is why the
shared mode exists. The probe's tag mode has not yet connected: in exclusive mode it stopped
because the reader was in use, and its single shared-mode run stopped because no card was on
the reader at that moment (`EMPTY`). Not yet verified: a connection to a real card and any
transceive with one, the LLVM-MinGW build, anything in ART.

Phases 2 and 3 (2026-12-15), what was run outside CI: `nfc_reader_test` 128/128 (the
shared fallback added; forcing it off fails six checks) and `nfc_broker_test` 54/54 (both
ends of the broker wire over a real Windows pipe, the host over the test's backend;
starting without the policy's answer fails two checks, not re-asking it fails eight), both
built with MSVC `/W4 /WX`; `nfc_jni.cc` compiled with MSVC against the JDK's `jni.h` and
minimal stand-ins for the AOSP headers; the new Java classes and `NfcReaderModeContractTest`
compiled with JDK 17 against minimal framework stubs, and the fixture run on a host JVM over
those stubs: 44/44 (two mutations, polling for an activity that is not resumed and
reporting a removed card as a plain `IOException`, each fail it). Not compiled with the
project's LLVM-MinGW/AOSP build and not run: binderd, the media host, the authority,
`services_zygote.cc`, `PackageManagerService`, `Services`, `ProtectedNfcPolicy`, the
launchers, and every Java class on ART.

On the laptop above, one `nfc_reader_probe --tag 3 --shared --reader-is-nfc ...` run (no
SELECT) with the Calypso card present: the reader was `PRESENT|INUSE`; the shared connection
succeeded over T=0 with a 19-byte ATR; the reader's GET DATA (`FF CA 00 00 00`) failed with
`SCARD_E_COMM_DATA_LOST` (`0x8010002F`), so the tag was delivered with an empty id; the card
was present, and was released without a reset. Whether that failed GET DATA affects the
card's answers to the application's next APDUs is not known: a probe that skips GET DATA
for Calypso-form ATRs has not been run. A reader that presents the card's own ATR rather
than building a PC/SC Part 3 one may pass class `FF` to the card; skipping GET DATA for such
tags (id empty, as now) may be the safer discovery and is for the maintainer to decide.

A real read (2026-12-16), on the same laptop with the same Calypso transit card and
Rav-Kav Online in the protected runtime, after the changes this record describes were
installed from a CI build: the app's read completed and its screen advanced. What the app
log showed, with no card data in it: the system server counted one NFC reader at start;
discovery sent the card nothing (no GET DATA); the app's SELECT by AID answered `9000` with
the 36-byte FCI (see below); its 21 following READ RECORD commands each answered `9000`
with 31 bytes; and there was no app crash. Two earlier builds failed here and explain two
rules above. First, discovery with the class `FF` GET DATA made every later APDU answer
`6D00`. Second, this reader answers a SELECT by AID with a bare `9000` and keeps the FCI
until GET RESPONSE (`00 C0 00 00 00` answers `6C24`, then `00 C0 00 00 24` returns the 36
bytes); the app's reader library then indexed the empty FCI and its worker thread died
(`ArrayIndexOutOfBoundsException`), which left the screen waiting even after the card was
removed. The runtime now sends that GET RESPONSE itself after a SELECT answered with a bare
`9000` and hands the app the FCI, as an ISO-DEP link does. The system server asks the desktop host for the
reader count again when the host is not up yet (only while the query's connection breaks,
every 0.5 s, no new attempt after 3 s, since `PackageManagerService` waits for it at every
start; the host's answer, "no reader" included, is final); before that the count
sometimes failed at start and the app reported that the device has no NFC component.
The broker refuses a session with `0x80040A09` while the app's window is not in the
foreground; the log shows the app asking again about once a second while that lasts. Not
verified: other readers, other cards, other apps, and more than this one successful read.

The Control Center's marking (2026-12-17): `tests/windows/shell/NfcReaderMarkingChecks.ps1`
(run by `CameraImagePickerChecks.ps1` in the Windows PowerShell 5.1 CI step) runs the
production reading, editing, writing and offer logic against a temporary file with the reader
list and the dialogs as stand-ins. Not yet verified on a PC with a reader: the PC/SC
observation, the dialog and the Settings > Device section.

## Open questions for maintainers

1. **Reader marking.** *Decided (maintainer, 2026-12-16, CONTRIBUTING.md):* reporting
   `android.hardware.nfc` and giving an app NFC access need the user's explicit approval
   first, never a name match on the reader. The user's `+NAME` marking is that approval and
   the only way a reader counts; no name, ATR or other observation marks a reader without
   the user, and there is no maintainer list of readers counted automatically. The Control
   Center proposes a marking from a read-only observation and writes it only on the user's
   choice (maintainer request, 2026-12-17; "Marking a reader in the Control Center"). Still
   open: keying by device instance ID rather than reader name.
2. **Adapter presence.** This record rejects an adapter that exists only while a card is
   present and requires a stable classification. Agreed?
3. **NfcA/NfcB.** Report `IsoDep` alone, or add `NfcA`/`NfcB` only for readers whose
   vendor-specific commands reveal the card type?
4. **T=0 transport.** Gesher completes case 2/4 APDUs over T=0 with GET RESPONSE and the
   `6Cxx` retry (ISO/IEC 7816-3), so apps receive what an ISO-DEP link gives. Is this the
   desired behaviour, including the GET RESPONSE class rule and leaving `62xx`/`63xx`
   warnings as they are?
5. **Reset on release.** Resetting an exclusively held card when a tag is released isolates
   apps from each other; is a reset acceptable for apps that release and re-acquire the
   same tag (Android keeps the card powered while it stays in the field)? A shared card is
   never reset.
6. **Exclusive or shared.** Windows' and vendors' services keep shared connections to
   every card on some PCs, so exclusive access may never be granted there. Should the
   runtime connect shared always, try exclusive first and fall back to shared, or follow a
   per-reader setting? Is per-APDU transaction atomicity enough, given that other clients
   may send commands between an app's APDUs? Should Gesher tell the user when another
   process holds a card exclusively?
7. **Scope.** *Decided (maintainer, 2026-12-16, CONTRIBUTING.md):* only a genuinely
   contactless reader (the PC's own contactless interface, or a contactless USB reader the
   user attaches) counts as the PC's equivalent of a phone's NFC; a contact-only smart-card
   reader must not be reported as NFC. Gesher has no reliable signal that tells a
   contact-only reader apart (see "Which readers are the PC's NFC readers"), so the user's
   marking of a contactless reader is what counts it, and the documentation tells the user
   not to mark a contact-only one.
