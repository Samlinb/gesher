# Windows Share: human test

What CI cannot run: Windows' Share UI needs an interactive desktop
(docs/windows-share.md). Record the Windows edition and build (`winver`) with
each result.

## 1. Native probe (no Android)

Build in a "Developer Command Prompt for VS" at the repository root:

```bat
cl /nologo /std:c++17 /EHsc /W4 /WX /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 /Icompat\devices ^
   tests\share\share_probe.cc compat\devices\share_win.cc compat\devices\winrt.cc ^
   /Fe:share-probe.exe ole32.lib user32.lib uuid.lib
share-probe.exe
```

(CI's `windows-host-contracts` job builds the same executable. With llvm-mingw, add
`-municode` for its `wmain`.)

| Step | Expected |
| --- | --- |
| Run `share-probe.exe` from an unelevated prompt | `Share UI available: yes`; a window "Gesher share probe (the app window)" opens |
| Wait | Windows' Share UI opens over that window; `state: showing` is printed |
| Look at the Share UI's preview | Title "Gesher share probe"; one file `gesher-share-probe.txt` |
| Choose a target app (e.g. Mail, or "Nearby sharing" to yourself) | The target receives the text and the file; `state: ended` follows within seconds of completion |
| Run again and dismiss the Share UI (Esc / click outside) | `state: ended` when Windows destroys the package, or 30 seconds after `ShareCanceled` (Windows 10 2004 and later), whichever comes first; on builds without `ShareCanceled`, when Windows destroys the package (at most 30 minutes). Record how long it took |
| Run again with a file argument: `share-probe.exe C:\path\to\photo.jpg` | The photo is offered with an image preview |
| Run again as a text share with a preview image: `share-probe.exe --preview C:\path\to\photo.jpg` | The Share UI shows the photo as the share's preview (thumbnail); choose a target (e.g. Mail): it receives the text "Text shared by the Gesher probe." and **no file attachment**; a target that shows the shared item's thumbnail may show the photo; the probe prints `preview: 0x00000000` and `state: ended` |
| Run `share-probe.exe --preview C:\does-not-exist.png` | The Share UI opens with the text and no preview; `preview: 0x…` prints a failure HRESULT |
| While the Share UI is open, click the probe window | The window stays responsive; the Share UI may close (then `ended`) |

Record `failed (0x…)` with its HRESULT if the UI does not open: in particular
`ShowShareUIForWindow` or `GetForWindow` failing for an unpackaged process.

## 2. Through an Android app

Install any app that shares text and a file through `Intent.createChooser`
(for example an app's "Share" on a document from its own storage).

| Step | Expected |
| --- | --- |
| Share text from the app, with two or more Android apps that accept text installed | Gesher's chooser lists the Android targets, then "Windows Share (Windows apps and devices)" last (Hebrew Windows: "שיתוף ב־Windows (יישומים ומכשירים של Windows)", right-aligned) |
| Choose Windows Share | Windows' Share UI opens over the app's window, title = the share's subject (or the chooser title), the text in the preview |
| Complete the share to a Windows app | The Windows app receives the text unchanged; the Android app returns to the foreground; no Android app opens |
| Share a file (a `content://` stream the app owns) the same way | The Windows target receives a file with the provider's display name and correct extension, and the same bytes |
| After completing or dismissing, look in `%TEMP%\gesher_share` | No `share-*` directory remains (allow a few seconds after completion) |
| Share with an app that passes a chosen-component callback (e.g. analytics-heavy apps) and choose Windows Share | The app shows no "shared to …" confirmation for an Android component; no crash |
| An app whose only target would be Windows (no Android app accepts the type) | The Share UI opens directly, without Gesher's chooser |
| Share a type exactly one installed Android app accepts | That app opens directly, without Gesher's chooser and without Windows Share |
| Share from an app that offers `file://` URIs | Windows Share is not listed |
| Share a link or text from an app that shows a rich preview image in Android's sharesheet (Android 10+: text with a `content://` image in `ClipData`/data and a read grant; for example a browser's or news app's "Share link", or a test app doing exactly that), with two or more Android text targets installed | "Windows Share (Windows apps and devices)" is listed |
| Choose it | Windows' Share UI shows the app's image as the share's preview (thumbnail), with the title and text |
| Complete the share to a Windows app (e.g. Mail) | The target receives the text (and subject) and no file attachment; a target that shows the shared item's thumbnail may show the image. After it ends, no `share-*` directory remains in `%TEMP%\gesher_share` |
| Repeat with an app whose preview image is unreadable or larger than 16 MiB (or without a read grant) | The Share UI opens with the text and no preview; the system server log has a `windows share: sharing without its preview image…` line |
| Share text whose `ClipData` carries a non-image `content://` URI (e.g. a PDF) | Windows Share is not listed |

Report: Windows build, app and version, which steps differ, and the
`windows share:` lines of the system server log.
