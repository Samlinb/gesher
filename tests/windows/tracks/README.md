Checks of one line of work each, run by `run-tests.ps1` in its own scope:
`NN-<track>.ps1`, using `Check`, `RunDex`, `NoDrive`, `$Dir`,
`$root` and `$bcp` from there. Keeping them apart lets branches add checks
without touching each other's lines.

CI runs seven isolated shards on each of Windows 2022 and Windows 2025:

- `native`: core libraries, POSIX, native libraries, processes, ARM64 and native networking.
- `desktop`: graphics, fonts, input, surfaces and process-helper controls.
- `windowing`: ANGLE, windows, popups, WebView, RTL, locale, lifecycle, the windows3 and windows4 tracks, and IME.
- `services`: system services, shell, networking, device services, devices, Bluetooth, libcore I/O and the geocoder.
- `contracts`: microG, web3, end-to-end, exec4, ptrace, browser, compatibility and system contract checks.
- `media`: media, recording, native media formats, OpenSL, the muxer and NDK extractor and codec checks.
- `compilation`: boot images, AOT policies, profiles and shared libraries.

`../test-shards.json` assigns every `.ps1` file in this directory to one owner.
A new, missing or multiply assigned track fails preflight rather than silently
losing coverage. Each shard runs the common VM/framework smoke checks.
Keep `33-input.ps1` in `desktop`, on a separate worker from `37-webview.ps1`.
On Windows Server 2022, placing the input track before WebView reproduces an
authenticated large-POST timeout with the same runtime and APK; the same
WebView prefix passes without the input track. The isolation preserves both
tracks and the complete WebView request, authentication and timeout checks.
Each shard preserves name order except that `windowing` runs `35-ime.ps1` last. The IME
track enables and activates a user-session input profile without restoring it
and documents a possible ImeBroker stall on Windows Server 2022. Running
it last isolates that input state from WebView and the other UI tracks while
preserving the earlier `34-windows.ps1` prerequisite. Tracks 30 and 32 also run
in each shard to prepare the graphics helper and the actual system fonts.
Shared process helpers are loaded from their
original function definitions without running their owner track's tests.

```powershell
pwsh -NoProfile -File tests/windows/run-tests.ps1 dist -Shard native
pwsh -NoProfile -File tests/windows/run-tests.ps1 dist -Shard native -ListTracks
pwsh -NoProfile -File tests/windows/test-test-shards.ps1
```

Without `-Shard`, the complete suite still runs in name order. The existing
`-FrameworkContractsOnly` local mode also remains available. CI runs those
contracts' tracks in their shards (`50-services.ps1` in services, `94-` to
`99-` in contracts, `30-graphics.ps1` and `32-fonts.ps1` in desktop), and
preserves `test (windows-2022)` and `test (windows-2025)` as summary checks: neither can pass if any of the seven
shards fails, is skipped or is cancelled. Each shard uploads its own results;
`TRACK_START` and `TRACK_END` record durations for subsequent balancing.

### Runtime file contracts

Track 50 requires `PositionedIoTest` through real libcore JNI. Track 94 also
requires fresh-VM temporary-directory operations and actual UNC file/temp I/O.
The UNC fixture creates one unique, hidden, temporary localhost SMB share over
an owned disposable directory, permits only the invoking Windows account, and
removes the share and files in `finally`. It restores `TMPDIR`, `TMP`, `TEMP` and
the Server service if it started that service. These checks require elevated
Windows test privileges and the SMB server cmdlets/service, as available on the
Windows 2022/2025 CI runners. Setup, operation and cleanup failures fail the
check; they are not treated as absent-feature passes. The services shard runs these same assertions with the graphics/font prerequisites.
