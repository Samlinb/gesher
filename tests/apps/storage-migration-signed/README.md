# Signed CE/DE storage migration

This fixture runs in an unlocked profile with distinct credential-protected
and device-protected contexts. It populates both SharedPreferences caches
and creates SQLite databases of the same name with different values in both
areas. The first process moves the credential-protected data to the
device-protected area, replacing its previous values and removing the source.
The second independently checks the persisted values and moves them back.
The third independently verifies the result. The runners require distinct
process identities (PID plus `/proc/self/stat` start-time ticks) and a single persistent fixture ID across all three phases.

Build once with Android SDK 36, Build Tools 36.0.0 and a JDK. Use the same
signed bytes on both platforms.

```sh
bash tests/apps/storage-migration-signed/build.sh "$ANDROID_SDK_ROOT" /tmp/storage-migration
bash tests/apps/storage-migration-signed/run-android.sh "$SERIAL" /tmp/storage-migration/storage-migration-signed.apk
```

The Android runner requires an explicit device serial and a device without
the fixture package installed. It uninstalls only that fixture on exit.

On Windows, the runner copies a prepared portable Gesher runtime's App
directory into a disposable profile and retains the logs.

```powershell
pwsh -NoProfile -File tests/apps/storage-migration-signed/run-windows.ps1 \`
  -PortableApp C:\Path\To\Portable\App \`
  -Apk C:\Path\To\storage-migration-signed.apk
```

The fixture calls the public migration APIs with all database handles closed.
Its results cover an unlocked profile and the app's own storage areas.
[Android 16 ContextImpl migration](https://android.googlesource.com/platform/frameworks/base/+/refs/tags/android-16.0.0_r4/core/java/android/app/ContextImpl.java#719)

## In CI

The framework job builds this fixture with the CI framework resources and signs it
with a disposable certificate. The package job runs `run-windows.ps1` against a copy
of the installed runtime. `run-android.sh` needs an Android device or emulator; no CI
job runs it, so the Android side is verified only when someone runs it by hand.

Numeric PIDs may be reused after shutdown. Both runners require three distinct
PID/start-time pairs from the app's real process metadata, while keeping the
same fixture data ID. Gesher backs that start time with Windows process creation
time; the Android runner reads the kernel's process stat. Reusing one live
process or changing the persisted data still fails the fixture.
