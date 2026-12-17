# Devices: location, sensors, cameras (devices track)

Design: [0043](decisions/0043-devices-hardware-apis.md). Tests:
`tests/windows/tracks/58-devices.ps1` with `tests/apps/devices` (`devices.apk`,
built in framework.yml), in the single-process mode and on the Gesher device.
Bluetooth, also in compat/devices, has its own page: [bluetooth.md](bluetooth.md).

## Pieces

| Piece | Where |
|---|---|
| Location service (`location`) | `app/java/com/gesher/server/LocationManagerService.java` (registered in `Services.create`) |
| Windows' location service | `app/java/com/gesher/server/WindowsLocation.java`, `compat/binder/desktop_location.h` (protected desktop ILocation), `compat/devices/location_win.cc` (direct WinRT Geolocator), `compat/devices/winrt.cc` (combase's WinRT functions looked up at run time) |
| framework-location (`LocationManager`, `ILocationManager`...) | not in framework.jar (on a device it is its own boot jar): `app/build.sh` puts the classes the framework build compiled from `frameworks/base/location/java` into gesher-app.jar, replacing app/compat-java's placeholders |
| Sensors | `compat/devices/sensors_jni.cc` (SystemSensorManager and BaseEventQueue natives, replacing device_standins.cc's), `compat/devices/sensors.cc` (Windows.Devices.Sensors; the stationary accelerometer; GESHER_SENSOR_TEST's sensors; one sampling thread) |
| Cameras | `compat/devices/camera_mf.cc` (Media Foundation capture devices, NV12 through an IMFSourceReader; GESHER_CAMERA_TEST's camera), `camera_metadata_jni.cc` (CameraMetadataNative over system/media's libcamera_metadata), `camera_frames.cc` (ImageReader, SurfaceUtils, frames into surfaces) |
| NFC reader mode | `compat/devices/nfc/` (PC/SC reader logic `nfc_reader.cc`, winscard backend `pcsc_win.cc`, sessions `nfc_session.cc`, the broker wire `brokered_nfc.cc`, natives `nfc_jni.cc`), `app/java/android/nfc/` (`NfcAdapter`, `NfcHost`, `Tag`, `tech/IsoDep`), `app/java/com/gesher/server/WindowsNfc.java`, `ProtectedNfcPolicy.java` (see "NFC reader mode" below) |
| Registration | `compat/devices/devices_jni.cc` (`register_gesher_devices`, a row in `compat/framework/android_runtime.cc` after the device stand-ins); `compat/devices/devices.cmake` (included from CMakeLists.txt) |

All natives are in dalvikvm.exe (libandroid_runtime's builtin library): the
installer ships nothing more. Windows' APIs are found at run time, so a
Windows without them (no location service, no Media Foundation) gets clean
"none" answers instead of a runtime that does not start.

## Location

- Providers `passive`, `network`, `fused`, `gps`. gps, network and fused are
  Windows' location service (gps asks for high accuracy); passive gets what
  the others report.
- Features: `android.hardware.location` and `location.network` always;
  `location.gps` only when Windows has a GNSS receiver (a present device
  interface of the GNSS driver class, `GUID_DEVINTERFACE_GNSS`, which Windows'
  location service uses for high-accuracy fixes). Google Play filters apps that
  require `location.gps` on it. `isLocationEnabled()` is Windows' setting for desktop
  apps ("Let desktop apps access your location"), or a test provider being on.
  The protected runtime uses Windows alone for real positions. The older direct
  runtime also counts the network provider's IP fallback unless microG suppresses it. `Settings.Secure`
  `location_mode` (`LOCATION_MODE_ON` / `LOCATION_MODE_OFF`) answers the same state,
  as Android's location service keeps it, since apps read it instead
  (react-native-wifi-reborn before a Wi-Fi scan). Writes to it are ignored, as
  `setLocationEnabledForUser` is: Windows' setting turns location on and off.
  (`location_providers_allowed` no longer exists from Android S on.)
- In a protected runtime the private SystemServer asks the existing desktop
  helper, launched as the authenticated Windows session user. Only that server
  can use the two location operations. The helper uses
  [ILocation status](https://learn.microsoft.com/en-us/windows/win32/api/locationapi/ne-locationapi-location_report_status)
  without reading coordinates or showing a permission prompt. The prompt on
  denial offers the exact Windows location privacy page.
- A fix requests the desired accuracy and waits for a bounded time for a
  [location report](https://learn.microsoft.com/en-us/windows/win32/api/locationapi/nf-locationapi-ilocation-getreport).
  Only a running provider with a current report can supply a fix. The helper
  checks permission again before returning the result. It preserves the
  report's UTC time and radius, and any supplied altitude, vertical accuracy,
  true heading and speed. It makes no claim about the sensor source.
  No coordinates are supplied on timeout, cancellation or denial. No separate
  lookup of a default position or IP fallback runs in this mode.
- Apps still need Android coarse or fine location permission and the relevant
  app operation. Coarse-only apps get locations snapped to a 2 km grid,
  without altitude, speed or bearing.
- Requests: listeners and PendingIntents (`KEY_LOCATION_CHANGED`,
  `KEY_LOCATIONS`, `KEY_PROVIDER_ENABLED`, `KEY_FLUSH_COMPLETE`),
  `getCurrentLocation` (a last location under 30 s old, else the next one
  within the request's duration), `getLastKnownLocation` (Windows' cached
  position the first time). Interval, minimum interval and distance, maximum
  updates and duration are honoured. Windows is polled at the shortest
  interval asked for (at least 1 s), only while a request needs it.
- Test providers: `addTestProvider` replaces a real provider of that name (or
  adds one), disabled until `setTestProviderEnabled`; `setTestProviderLocation`
  delivers mock locations (`isMock()`). Any app may add them (Android asks for
  the mock-location app op; Gesher's app ops allow everything).
- `PROVIDERS_CHANGED_ACTION` is broadcast on provider changes, and `MODE_CHANGED_ACTION`
  (with `EXTRA_LOCATION_ENABLED`) when location as a whole turns on or off; observers of
  `location_mode` are notified too. Windows has no notification for its setting:
  a change is seen when a request polls Windows, a test provider changes, or
  `location_mode` is read (background refresh after 10 s). The protected
  runtime also checks Windows before disclosing a cached real position.
- Not there: a geocoder (`Geocoder.isPresent()` is false and its calls throw
  IOException; final: Windows.Services.Maps' MapLocationFinder answers
  InvalidCredentials without a Bing Maps key, checked on the runners by
  58-devices.ps1 and locally; hwsvc2, ADR 0051), GNSS status, NMEA and measurements (accepted, never called
  back), geofences (accepted, not monitored).
- `ActivityManagerService.isIntentSenderTargetedToPackage` (as Android's): the
  client checks it before registering a PendingIntent.

### Country (`country_detector`)

`CountryDetectorService` answers `android.location.CountryDetector` (`ICountryDetector`)
as AOSP's `ComprehensiveCountryDetector` does on a device without a mobile network, a
SIM or a location-based country: the country of the system's locale settings, with
source `Country.COUNTRY_SOURCE_LOCALE`. On Windows that setting is the user's "Country or
region" (`GetUserDefaultGeoName`, or `GetUserGeoID` + `GetGeoInfoW(GEO_ISO2)` before
Windows 10 1709), a preference rather than a detection, so it is never reported as
NETWORK, LOCATION or SIM. When Windows has no two-letter code (a UN M.49 area such as
`419`, or no natives), the answer is AOSP's own fallback: the default Locale's country.
Location gives no country (there is no geocoder). Listeners get the current country when
added and again when it changes (WM_SETTINGCHANGE, `WindowsHost.EVENT_SETTING_CHANGED`).
Tests: `tools/test_country_detector_contracts.py` (host, AOSP classes from android-all),
`tests/country-detector/home_region_windows_test.cc` (windows-host-contracts) and
`gesher.services.CountryDetectorTest` (track 95-browser.ps1).

## Caption style (`CaptioningManager`)

`android.view.accessibility.CaptioningManager` reads Settings.Secure keys
(android-16.0.0_r4). `CaptioningBridge` keeps the style keys equal to Windows' caption
style (Settings > Accessibility > Captions; `Windows.Media.ClosedCaptioning.ClosedCaptionProperties`,
read by `compat/devices/caption_win.cc`), at start and on Windows' `PropertiesChanged`
(where Windows has it) and WM_SETTINGCHANGE. The mapping (`CaptioningSettings`): named
colors and opacities become ARGB (Windows' computed color when only the opacity is set),
the edge effect an edge type (Uniform is an outline), the font style one of Settings'
typeface names, the size a font scale (50 to 200 %). A Windows "Default" is an
unspecified field of the custom style (`COLOR_UNSPECIFIED`, `EDGE_TYPE_UNSPECIFIED`), so a
player keeps its own; all Default means no key, CaptioningManager's own default preset.
Windows has no "show captions" or caption-language preference, so
`ACCESSIBILITY_CAPTIONING_ENABLED` and `_LOCALE` keep Android's defaults. A changed key
notifies its observers, which is how CaptioningManager's listeners hear of it.
Tests: `tools/test_captioning_contracts.py`, `tests/captioning/caption_windows_test.cc`
(windows-host-contracts) and `gesher.services.CaptioningWindowsTest` (track 95-browser.ps1).

## Sensors

- Windows.Devices.Sensors' default accelerometer, gyrometer, magnetometer,
  light sensor and orientation sensor, when the PC has them, as
  TYPE_ACCELEROMETER (m/s^2, Android's sign), TYPE_GYROSCOPE (rad/s),
  TYPE_MAGNETIC_FIELD, TYPE_LIGHT and TYPE_ROTATION_VECTOR (the quaternion).
  Readings are polled at the rate asked for; on-change sensors report changes
  only. The CI runners have no Windows sensor (their list is Gesher's
  stationary accelerometer, below, unless `GESHER_SENSOR_FALLBACK=0`).
- The package manager's system features follow the same list
  (`PackageManagerService.addSensorFeatures`, through `WindowsSensors`):
  `android.hardware.sensor.accelerometer`, `.gyroscope`, `.compass` (the
  magnetometer) and `.light` when SensorManager lists that type, so
  `hasSystemFeature` and Google Play's filtering agree with `getDefaultSensor`.
  The rotation vector has no feature of its own. Without a sensor no feature
  is claimed. Gesher's stationary accelerometer (below) declares no feature:
  it is a desktop default, not hardware, and the native list marks where each
  sensor comes from (`Origin` in `compat/devices/sensors.h`), so
  `WindowsSensors.types()` gives only Windows' sensors and, under the test
  switch, `GESHER_SENSOR_TEST`'s. On a PC without
  an accelerometer, `hasSystemFeature` and feature filtering (an app's required
  `<uses-feature>`) answer that there is none, while an app that asks
  SensorManager gets the gravity-only reading. The features are the system server's list at boot, like every
  system feature (docs/system-features.md): a sensor attached later appears in
  SensorManager in newly started app processes, and in the features after
  Gesher restarts. The feature says the sensor exists, as on Android; how closely
  a real PC sensor meets the CDD (section 7.3: rates, ranges, magnetometer
  calibration) is not established, as no real sensor has been checked (below).
  Checked by `PackageServiceQueriesTest` in the framework-fixes track. Through
  `ServiceFixtureRunner` (which registers the runtime natives): with
  `GESHER_SENSOR_TEST=1`, the test accelerometer and light sensor are
  `hasSystemFeature` and `getSystemAvailableFeatures` answers; with the
  defaults, SensorManager's native list holds the stationary accelerometer and
  no sensor feature is declared; with `GESHER_SENSOR_FALLBACK=0`, the list has
  no stationary accelerometer and still no feature. Its plain run has no
  natives, so it checks only the mapping and that nothing is claimed without a
  sensor.
- `GESHER_SENSOR_TEST=1` adds a test accelerometer (gravity on Z) and a test
  light sensor (250 lux), below the framework's natives, so the whole path is
  checked where there is no hardware.
- When Windows has no accelerometer, gyrometer or orientation sensor, Gesher
  adds "Gesher Stationary Accelerometer" (vendor Gesher): a PC stands still, so
  it reads gravity only, on Z (lying face up), continuously, at up to 100 Hz.
  Z rather than an upright monitor's Y is deliberate: an app's
  OrientationEventListener then reports no tilt (ORIENTATION_UNKNOWN), so apps
  that follow the device's tilt do not rotate their content on a desk.
  This is a maintainer-approved desktop default (CONTRIBUTING.md). It is the
  same in every process and mode (single process and the Gesher device's app
  processes; the native sensor list decides, nothing is set per package), and
  any real motion sensor replaces it. A motion sensor class Windows fails to
  activate (rather than reporting none) keeps it out, so it never stands in for
  hardware that is present. It declares no system feature (above).
  `GESHER_SENSOR_FALLBACK=0` turns it off:
  the list is then empty on the runners and `registerListener` answers false.
  Both are checked in the single-process mode.
- Each event queue is an eventfd watched by the queue's Looper, as Android's
  is a BitTube's fd; events are dispatched on the Looper's thread
  (`dispatchSensorEvent`, `dispatchFlushCompleteEvent`). No direct channels,
  no data injection, no dynamic sensors.
- NDK sensor inventory and ordinary Looper event queues use the same sources,
  handles and boot-time event timestamps as the Java path. Native accelerometer,
  gyroscope and magnetic-field sampling requests use at least a 5 ms interval.
  Elevated-rate access with `HIGH_SAMPLING_RATE_SENSORS` needs a permission-verified
  native path. Native direct channels and additional-info events are unavailable.

## Cameras

For a manual check on a Windows PC with a real camera, build the optional
`physical_camera_probe` target and run `physical_camera_probe.exe --check-live-camera`.
It opens the first usable physical camera, requests five NV12 frames and exits
without saving or displaying them. It rejects the test-camera setting. This
exercises the broker's Media Foundation discovery and revocable capture code
in the test process. An installed app still needs separate permission, broker
and preview checks.

During protected discovery a device missing from the usable list now has a
diagnostic by index (missing identifier, reader error, first native type
error or no supported sizes). When every probe failed transiently within
1.5 seconds, the broker waits 150 ms and enumerates once more before the
app caches its camera list. A permission denial rules out this retry.

- NDK Camera2 (`compat/devices/camera_ndk.cc`) provides `ACameraManager_*`
  enumeration and `ACameraDevice` open/close over the same Camera2 service.
  Camera characteristics, capture requests and sessions are not implemented,
  so `dlopen("libcamera2ndk.so")` stays unavailable and an app that probes the
  library keeps using Java Camera2.
- `media.camera` (`CameraService`, cameraserver's ICameraService) runs in the
  app's own process: `Services.installInProcess` (single process) and
  `GesherAppProcess` (each app process of the Gesher device) put it into the
  process's ServiceManager cache, where CameraManager looks first. A request's
  Surfaces are that process's objects, which no binder transaction could carry.
- Devices: Media Foundation's video capture devices (`MFEnumDeviceSources`,
  read with an `IMFSourceReader`, NV12 out with video processing), ids "0",
  "1"... in Windows' order. The reader has advanced video processing on
  (`MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING`), so cameras that only
  offer YUY2 (or MJPG, decoded by Windows) still give NV12.
- The test camera (`GESHER_CAMERA_TEST=1`) comes last. It is a Media Foundation
  media source of Gesher's own (`TestSource` in camera_mf.cc: a live
  IMFMediaSource with one stream offering YUY2 at 640x480 and 320x240, 30
  frames a second (`MF_MT_FRAME_RATE` 30/1, so 33333334 ns minimum frame durations); Y = x + y with a moving bright square in rows 0-31, gray
  chroma), read through the same path as a PC's camera: the same
  `IMFSourceReader` with video processing (YUY2 converted to NV12 by Windows),
  `ReadSample`, the same sample copying, the same Camera2 service above. Only
  where Media Foundation's DLLs are missing does it fall back to frames made
  directly as NV12 (logged as "without Media Foundation"; the checks then fail,
  since they ask for the Media Foundation path).
- What a real camera adds that CI does not exercise: `MFEnumDeviceSources`
  finding a device and `IMFActivate::ActivateObject` (the runners have no
  capture device, so the enumeration answers 0), the Frame Server and the
  driver below a real camera's source, MJPG decoding, the camera privacy
  setting (a denied app gets E_ACCESSDENIED from ActivateObject or ReadSample,
  reported to Camera2 as an open or capture error), and real exposure and
  timing. A virtual camera (`MFCreateVirtualCamera`, Windows 11) needs the
  source as a registered COM server and the Frame Server service; not done.
- Characteristics: an EXTERNAL-level camera (as Android's USB cameras): fixed
  focus unless the camera really focuses (below), auto exposure and white
  balance, YUV_420_888, PRIVATE and JPEG at the
  device's sizes, LENS_FACING_FRONT unless configured as the rear camera
  (`GESHER_CAMERA_REAR_ID`; the test camera: BACK), one partial
  result, the available request/result/characteristics keys.
- Explicit shared front/rear selection: `gesher-app cameras` lists the available
  cameras; `gesher-app cameras both CAMERA_ID` lets the user choose one physical
  Windows camera for apps requesting either facing. Gesher lists front and rear
  aliases of that same capture source. This is an opt-in desktop adaptation,
  not an additional physical camera: sizes, frame rates, autofocus, permissions
  and camera privacy remain those of the real device. It does not promise
  simultaneous capture through both aliases. `gesher-app cameras rear CAMERA_ID`
  selects rear mounting only; `gesher-app cameras reset` clears the choice.
  The selected Windows device's encoded identifier is stored with a `both:`
  prefix in the existing `camera-rear` setting and passed through
  `GESHER_CAMERA_REAR_ID`. Restart the running Gesher device after changing it.
  A disconnected selection does not promote a different camera.
- Rates and session capabilities (#56 C01): each size's minimum frame duration
  (and a JPEG's stall duration) is the fastest rate any of the device's native
  media types offers at that size (`MF_MT_FRAME_RATE` over YUY2, NV12, MJPG...;
  the device line's `WxH@ns`, `NativeModes` in camera_mf.cc), and opening a
  size selects that native type, so a webcam that offers 1080p only at 5 fps
  says so (and CameraX's RECORD size becomes the largest size that really runs
  at 30 fps). The AE target FPS ranges are `[F/2, F]` and `[F, F]` for the
  device's fastest rate F (rounded down, 29.97 and 59.94 counting as 30 and
  60), and `[x, x]` for each CamcorderProfile frame rate x, as Android requires
  of LEGACY and better cameras. CamcorderProfile's videoFrameRate is the
  camera's real rate at the profile's size (`camcorderProfileFrameRates`), so a
  webcam whose 1080p runs at 5 fps has a 5 fps 1080p profile. The preview and
  still templates default to `[F/2, F]`, the record and video-snapshot ones to
  `[F, F]`.
  Like AOSP's external camera HAL, a session runs at the size of its largest
  configured stream (JPEG included): `endConfigure` opens it once at that size's
  fastest rate, and the other streams get its frames scaled. When a request's
  CONTROL_AE_TARGET_FPS_RANGE maximum changes, the capture thread (between
  frames) switches to that size's native type whose rate is the fastest not
  above the maximum, an uncompressed type at equal rates (`applyRequestedRate`,
  `SetRate` in camera_mf.cc; the device line keeps every rate of a size,
  `WxH@D1/D2...`); a size with no rate that low uses its slowest and logs it.
  Only a range change switches, never a still capture. So `[x, x]` for a
  profile is reached when recording at the profile's size; at another session
  size only if that size has a type that slow, the same limit as AOSP's
  external cameras. Results report the selected rate's frame duration as
  SENSOR_FRAME_DURATION and no SENSOR_EXPOSURE_TIME (Windows reports none). A JPEG's stall duration is the larger of its size's
  frame duration and an encode bound of 25 ms per megapixel (an assumed upper
  bound, not a measurement): the capture thread encodes it with YuvImage before
  the next frame, so a 4K JPEG holds the stream for about 207 ms. Only uncompressed and MJPG progressive types
  are used (no H.264 or interlaced ones); for equal rates an uncompressed type
  is preferred.
  REQUEST_MAX_NUM_OUTPUT_STREAMS is 3 processed and 1 JPEG output, which covers
  every mandatory stream combination of an EXTERNAL camera; the support query
  and `endConfigure` refuse more (onConfigureFailed). An output in any format
  whose consumer is not flexible (SurfaceUtils' `isFlexibleConsumer`, e.g. an
  ImageReader with a video encoder's usage) must have one of the device's sizes,
  as an EXTERNAL camera refuses others. Gesher's window and codec input surfaces
  report a preview usage (GPU-sampled and CPU-read), so they are flexible. A
  flexible consumer (CPU-read ImageReader, GPU-sampled or window surface) of
  another size is admitted, as cameraserver admits it, and gets the frames
  scaled to its own size (cameraserver would instead round its buffers to the
  nearest offered size). No physical camera ids (not a logical multi-camera), so
  physical-camera routing is refused. Measured per-frame timing and exposure
  are C02.
- Autofocus: a camera has it when its driver's focus control
  (`IAMCameraControl`, which Media Foundation's capture source answers to
  `QueryInterface`; UVC's Focus (Absolute) and Focus, Auto controls) reports
  both the automatic and the manual flag over a range of lens positions
  (`HasAutofocus` in camera_mf.cc; the device line's `af` flag,
  `WindowsCamera.Device.autofocus`). The test camera has fixed focus. Such a
  camera offers CONTROL_AF_AVAILABLE_MODES AUTO, CONTINUOUS_VIDEO and
  CONTINUOUS_PICTURE (not OFF: manual focus by LENS_FOCUS_DISTANCE is not
  implemented), a nonzero LENS_INFO_MINIMUM_FOCUS_DISTANCE (10) in the
  unspecified units of UNCALIBRATED distances (it claims no real distance), no AF regions, and continuous focus in the default
  requests (CONTINUOUS_VIDEO for record and video snapshot). A fixed-focus
  camera keeps `{OFF}`, 0 and AF state INACTIVE as before.
  `CameraAutoFocus` runs Android's AF state machine on the capture thread: the
  driver focuses (its automatic focus on in the continuous modes and during an
  AUTO scan) and a lock turns it off with the lens kept where it is (the
  position read back and set as manual). A UVC control does not say when a scan
  has ended, so Gesher observes it: converged when the reported lens position
  and the centre's sharpness (normalised luma gradient) stay still for 400 ms
  after at least 600 ms of scanning; failed after 4 s (a dark or featureless
  picture never converges). A converged scan is locked, then the picture must
  keep 80% of its sharpness 150 ms later, else NOT_FOCUSED_LOCKED. Triggers
  follow CaptureResult's tables: AUTO's START scans (ACTIVE_SCAN, then
  FOCUSED_LOCKED or NOT_FOCUSED_LOCKED), CANCEL stops; in the continuous modes
  the driver's scans are PASSIVE_SCAN/PASSIVE_FOCUSED/PASSIVE_UNFOCUSED, START
  locks (CONTINUOUS_PICTURE during a scan once it ends), CANCEL resumes.
  LENS_STATE is MOVING during a scan. `FEATURE_CAMERA_AUTOFOCUS` is reported
  only when the camera reported as `FEATURE_CAMERA` (a configured rear camera)
  has autofocus, as Android defines it for the rear camera. Not verified
  without such a camera: drivers that report a stale lens position while
  focusing automatically would move the lens at the lock (the sharpness check
  then reports NOT_FOCUSED_LOCKED), and whether a driver keeps a locked focus
  when the legacy `takePicture` reopens the device (Gesher locks it again).
- Orientation (maintainer-approved desktop adaptation, CONTRIBUTING.md): the
  frames are upright for the desktop monitor and Gesher does not rotate preview
  buffers for the legacy `setDisplayOrientation`. So SENSOR_ORIENTATION and the
  legacy `CameraInfo.orientation` follow the display rotation of the Activity
  using the camera (its own `Display.getRotation()`; the focused task's only in
  a process without an Activity, as a service): Android's formulas then ask
  for no rotation and apps keep unswapped preview sizes in landscape tasks.
  A rear camera reads the Activity's rotation in degrees (90 at ROTATION_90), a
  front camera its mirror (270 at ROTATION_90), the same through Camera2, the
  legacy API and CameraX. A PC's camera is reported FRONT (and
  FEATURE_CAMERA_FRONT) unless configured as rear: it faces the user
  (maintainer decision, CONTRIBUTING.md). An app that caches the value (CameraX caches
  CameraCharacteristics per process) keeps the rotation of its first read; a
  later change of its task's orientation is not followed.
- `CameraDeviceUser` (CameraDeviceClient): streams from OutputConfigurations,
  `submitRequestList` (bursts get their frame numbers at submission; the
  repeating request one per frame), `cancelRequest`, `flush`, `waitUntilIdle`,
  default request templates (preview, still, record, video snapshot), and a
  capture thread that owns the Windows device. `endConfigure` has it open the
  device at the largest configured size (reopened when a later configuration
  needs another size) and waits for that, up to 10 s, as cameraserver
  configures the streams before the session's `onConfigured`: the open (a
  cold Media Foundation source reader with its video processing has taken
  over 2 s on CI runners) does not delay the first frame of a request made
  after `onConfigured`. An open that fails there is retried by the first
  request, which reports the failure. Then one frame per request, for each
  target: an ImageReader gets YUV_420_888 (I420 planes),
  PRIVATE (the same I420, no visible planes; the reader also has a native
  producer Surface, so apps can draw into it), RGBA_8888 or JPEG (encoded with YuvImage, else a Bitmap), scaled to the
  reader's size; another surface with a native window gets RGBA through
  `ANativeWindow_lock`. Then `onCaptureStarted` and the result
  (`CameraMetadataInfo.metadata`, SENSOR_TIMESTAMP and the 3A states).
  `onDeviceIdle` when nothing is left. A second client of the same camera
  evicts the first (onError DISCONNECTED), as cameraserver does.
- Permission: `connectDevice` checks the current `android.permission.CAMERA`
  grant through `IPackageManager.checkUidPermission` on every open. Its attribution
  must identify the local application UID/PID (or the Android calling-identity
  sentinels), and `getPackageUid` must confirm that the named package belongs to
  that UID. Same-UID sibling attribution remains valid. Denial produces
  `ERROR_PERMISSION_DENIED` (a SecurityException in the app), before replacing
  an existing camera owner. Declaring CAMERA alone is insufficient.
- Natives: `CameraMetadataNative` over system/media's libcamera_metadata
  (`camera_metadata_jni.cc`; no vendor tags; a Parcel carries the packed
  buffer, in-process only); `CameraDeviceImpl`'s result queue natives answer
  "none"; `ImageReader`/`SurfaceImage` (`camera_frames.cc`): images in process
  memory, the reader's Surface a plain Java Surface only these natives know;
  `SurfaceUtils` (size, format, usage of readers and native windows). An empty
  `libmedia_jni.so` builtin is registered when nothing else provides one
  (ImageReader's static initializer loads it).
- Legacy `android.hardware.Camera` (hwsvc2, ADR 0051): the same devices as
  Camera2, in the app's process (`LegacyCamera`, natives in camera_frames.cc that
  call it): ids in Windows' order, a PC's camera FRONT, the test camera BACK;
  parameters of a camera without flash, zoom or face detection; preview
  callbacks (NV21 or YV12, callback buffers) and a preview surface with a native
  window; `setPreviewTexture` accepted without frames; `takePicture` (shutter, a
  null raw image, postview, JPEG at the picture size; the preview stops);
  `autoFocus` succeeds at once with fixed focus; on a camera with autofocus the
  focus modes are auto (the default), continuous-video and continuous-picture,
  `autoFocus` (while previewing) is the AF trigger of the preview's
  `CameraAutoFocus` and answers success or failure when the lens is locked, and
  `cancelAutoFocus` cancels it; a current CAMERA grant is required, else `Fail to connect to
  camera service`. Without a camera: `getNumberOfCameras()` 0, `open()` null.
- `MediaStore.ACTION_IMAGE_CAPTURE`: Gesher Camera (`app/gesher-camera`,
  `gesher-camera.apk` next to dalvikvm.exe; `CameraApp`): the persistent device
  installs it at its start when Camera2 has cameras and removes it when there are
  none (so without a camera nothing resolves it, as on a device without one). A
  Camera2 preview in an ImageView with Take photo and Cancel; the JPEG (largest size)
  goes to EXTRA_OUTPUT (RESULT_OK) or comes back as a 160-pixel-wide thumbnail in
  `data`. It requests ordinary runtime CAMERA consent before starting camera work;
  refusal returns `RESULT_CANCELED`. `com.gesher.camera.extra.AUTO_CAPTURE_MS`
  takes it by itself after permission admission (tests).
- Camera2 checks the authenticated package's effective camera AppOps mode before
  assigning the device. It starts one operation when opening the capture source
  and ends it on failure, close, eviction or revocation. A mode or foreground
  change that removes access disconnects the owner with `ERROR_CAMERA_DISABLED`.
  The capture worker closes any source it owns when an in-flight read returns.
  [Android 16 camera service](https://android.googlesource.com/platform/frameworks/av/+/refs/heads/android16-release/services/camera/libcameraservice/CameraService.cpp)
- [#56/C07](https://github.com/gesher-runtime/gesher/issues/56) also tracks
  ongoing Legacy Camera enforcement, trusted proxy attribution, sensor privacy
  and target-runtime validation. The
  [original admission report](research/camera-permission-admission-2026-11-22.md)
  records the initial permission and UID validation.
- Not there: reprocessing, offline sessions, extensions, torch, high-speed
  sessions, multi-resolution readers, ImageReader surfaces used by other
  producers than the camera (MediaCodec...), preview into SurfaceView or
  TextureView (they get no native window on Gesher today; frames go to any
  surface that has one).

### Choosing an image instead of the camera (Control Center setting)

An alternative operation for a missing PC capability, approved by the maintainer
and off by default (CONTRIBUTING.md): a PC usually has no rear camera to
photograph a document such as a cheque. The Control Center's Camera card has
"Allow choosing an image from the PC instead of taking a photo", stored as
`image_picker_fallback=true` in `<data>/system/camera.properties`.

- While it is on, the camera list ends with `gesher-image-picker`
  (`CameraImageSource.DEVICE_ID`), a fixed-focus rear camera whose frames are an
  image the user selects with the Windows file picker when an app starts using
  it (offered at 2592x1944, 1920x1080, 1280x960, 1280x720 and 640x480; the image
  is scaled into the configured size with its shape kept, on black). After picking
  an image file, a native preview dialog lets the user adjust zoom (including
  zooming out below 100% to add black margins for apps with viewfinder guides such
  as cheque deposit) and drag to reposition before the image is sent to the app.
  The image cannot be dragged out of the frame: zoomed in it pans until its edge
  meets the frame's, zoomed out until it touches the frame's edge. The framing is
  chosen in the preview's frame; a frame of another size (a legacy picture at its
  picture-size, another Camera2 stream) shows the same image point at its centre
  with all of the previewed view inside it, so a different aspect ratio adds view
  on one side rather than losing what the user framed. Only the part of the image
  inside the frame is decoded (a region decode, at the coarsest sample with an
  image pixel per frame pixel), so zooming in costs no more memory than the fitted
  image; a BMP or GIF without region decoding is decoded whole at that sample.
  Opening one
  of the PC's cameras asks first: "Use the PC camera" or "Choose an image from
  the PC". Without the setting nothing changes. The image is shown as Windows
  shows the file (its EXIF orientation applied), and has nothing to focus: an
  autofocus PC camera used for an image answers `autoFocus` at once and its
  Camera2 AF state stays INACTIVE, as a fixed-focus camera.
- The PC-camera answer is kept from an app's open of the camera until it closes
  it. For a selected image in the legacy Camera API, each explicit `startPreview`
  selects a new image, even if the previous preview is still running: scanners
  can start the second side of a cheque or retry without releasing the Camera.
  The old preview stops before the picker opens, so its image is not scanned as
  the next side while the user is choosing. Selected-image callbacks check the
  preview and callback generations on Camera's event Looper before dispatch:
  stale callbacks are discarded, and app-supplied buffers not yet delivered are
  returned to the buffer pool. Buffers already owned by the app are not reclaimed.
  Cancelling leaves the preview stopped
  rather than replaying the old image. Individual preview frames and
  `takePicture`'s internal picture-size reopen keep the current image and do not
  ask again. Camera2 keeps the image until the client closes its camera.
  A cancelled question fails the client's opens (`ERROR_CANCELLED`): Camera2's
  frames do not ask again, while a legacy
  `startPreview` that failed after a cancel asks again when the app retries it.
  Legacy `Camera.open()` and
  `getParameters()` do not ask (apps probe a camera that way); `startPreview` asks,
  outside the session's lock, and Camera2 asks when the capture thread first opens
  the device.
- The camera service runs in the app's process, which neither reads data/system
  nor opens the PC's files (and, in an AppContainer, cannot): the system server's
  `gesher.camera_source` (`CameraSourceService`) answers whether the setting is on
  and shows the question and the file picker, owned by the app's process. Choosing
  requires the caller's CAMERA grant, as opening the camera does, and only one
  question is open at a time (it holds a binder thread until the user answers; another
  caller meanwhile is refused, as a cancel). The selection is admitted as the
  document picker admits one (canonical, local, not in Android/data, obb or sandbox),
  must start as a JPEG, PNG, GIF, BMP or WebP image does and be at most 32 MiB, and
  reaches the app's process as a read-only descriptor; the log names only the file.
  The file's bytes, its metadata included, are in the app's process while it decodes
  them.
- `MediaStore.ACTION_IMAGE_CAPTURE` keeps going to Gesher Camera, installed at the
  device's start when there is a camera or the setting is on; its Camera2 open asks
  the same question, and the photo it takes, written to `EXTRA_OUTPUT` with the
  requesting app's own URI grant, is the selected image at the camera's largest size.
- The setting is followed as it changes for the camera list and the question. What
  the device decides at its start follows it at the next start: `FEATURE_CAMERA`
  (the selected-image camera is a rear camera) and whether Gesher Camera is
  installed on a PC without a camera. An app that cached the camera list keeps it.
- Validation: `tools/test_camera_image_picker.py` runs the production classes
  (including the Binder round trip and the descriptor) over framework shims, and
  `tests/windows/shell/CameraImagePickerChecks.ps1` the Control Center's file
  handling. The Windows question and file picker and an app's live use of the
  frames are not exercised in CI.
- `tools/test_legacy_camera_image_picker.py` runs the complete production legacy
  camera session, preview threads and selected-image source with host adapters
  for framework/graphics, permission checks, surface delivery and JPEG encoding.
  It checks distinct images on consecutive explicit starts (with and without
  `stopPreview`), stale callback rejection, manual-buffer ownership, still-capture
  reuse, cancellation/retry, and stopping while the picker waits. On Windows,
  also check a two-sided scan with both the dedicated image camera and an image
  selected through a physical camera's source question;
  confirm the second side and a retry each allow selecting a different file.

## NFC reader mode

Design: [ADR 0099](decisions/0099-nfc-reader-mode-over-pcsc.md). Android apps that read
contactless cards (ISO-DEP and Calypso transit cards) use the PC's contactless PC/SC
reader: a USB reader, or a laptop's NFC interface that Windows exposes as a smart-card
reader.

**Which reader.** A reader counts as the PC's NFC reader only when the user marked it as
the PC's contactless reader. The marking is the user's explicit approval (maintainer
decision, CONTRIBUTING.md): no reader name, attribute or card makes a reader NFC by itself,
since names mislead in both directions (a laptop's contactless interface may be called "...
Contacted SmartCard 0") and PC/SC reports no reliable contactless attribute. Only a
genuinely contactless reader (a USB contactless reader, a laptop's NFC interface) may be
marked; a contact-only smart-card reader must not be, and an unmarked reader is not counted,
whatever card lies on it. The marking is the `nfc-readers` file in the desktop Gesher
directory (`%LOCALAPPDATA%\Gesher\nfc-readers`), one entry per line, the exact PC/SC reader
name after `+` (the PC's NFC reader) or `-` (not NFC):

```
+Broadcom Corp Contacted SmartCard 0
```

`nfc_reader_probe` lists the readers and whether each name looks contactless (a hint for
the user, never a classification), without connecting to any card. It does not read the
`nfc-readers` file: `--reader-is-nfc NAME` treats one reader as marked, to try a marking
before writing it. The marking takes effect at the next start of the device
(`gesher-app shutdown`), when system features are computed; with no reader marked, the
system server asks nothing about readers at start. gesher-app passes the file as
`GESHER_NFC_READERS`, and the protected runtime reads it into its desktop resources snapshot.

**Marking a reader in the Control Center** (`tools/package/gesher-panel-nfc.ps1`; ADR 0099,
"Marking a reader in the Control Center"). The user may edit the file by hand, or let the
Control Center write it; it writes only after the user chooses, for one named reader:

- *The offer.* Once per Control Center start, shortly after its window appears and only
  while the window is active with nothing else open over it (App info, another dialog, a
  file picker; until then it tries again every two seconds), a reader that Windows lists,
  that the file does not
  mention (neither `+` nor `-`) and that looks contactless is offered in a dialog. It looks
  contactless when its name has a word `nfc_reader_probe`'s hint looks for ("Contactless",
  "PICC", "NFC", "CL", not "SAM") or the card already on it has a PC/SC Part 3 ATR; the
  dialog says that this is only a guess. It tells the user to choose "Use as NFC reader" only
  for a contactless reader (a USB contactless reader, the laptop's NFC area) and never for a
  contact reader into which a chip or ID card is inserted. "Use as NFC reader" writes
  `+NAME`, "Not NFC" writes `-NAME` (the reader is not offered again), and "Not now", the
  default button (Enter or Escape), writes nothing: the reader may be offered at the next
  start. No reader, a stopped Smart Card service, a reader the file already mentions, or a
  file that cannot be read reliably (below): no dialog. A marking saved from the offer is
  shown at once in Settings > Device if it is open.
- *Settings > Device > NFC reader* lists the readers Windows shows, each with the marking that
  counts for it ("The PC's NFC reader", "Not NFC", "Not marked: not used for NFC", with "looks
  contactless" for an unmarked reader the hint names), and a Change button that opens the same
  dialog with the current marking. With no reader it says that Windows lists none. When the
  file cannot be read reliably (larger than 4096 bytes, each character past U+FFFF such as an
  emoji counting 6 bytes as the Java route hands it to `ParseReaderMarkings` in JNI's
  modified UTF-8; not valid UTF-8; a control character other than a line end such as a tab or
  a CR alone; a link or folder in its place; or a file that could not be opened), parts of
  Gesher may read different markings from it, so the section says so, shows each reader as "Unknown", turns the Change buttons off, and
  nothing is offered or written until the file is fixed or deleted.
- *Observation* is read-only: `SCardListReaders` and `SCardGetStatusChange` without waiting,
  for the names and the ATR of a card already present; no card is connected or sent
  anything. If the list cannot be read, the section says so (with the smart-card error, or
  that a Control Center component did not load or failed).
- *Writing* replaces only that reader's `+`/`-` entries with one line (in place of the first,
  else at the end; entries before and after the first on its line stay before and after the
  new line, so no entry changes its order) and keeps every other line, comment, entry, line
  end and a byte order mark; the new line, and a last line that gains a line after it, end as
  the file does (CRLF when it has one, else LF), so no CR or LF is left alone. It refuses, and
  writes nothing, rather than cut anything: a reader name an entry cannot carry exactly in
  both runtimes (`|`, control characters, trailing spaces or tabs, or a character past U+FFFF
  such as an emoji, which the unprotected runtime's JNI path spells differently from PC/SC), a
  file that cannot be read reliably (above), a result past 16 entries or 4096 bytes (counted
  as above), or a change that would alter another reader's marking (removing a reader's extra
  entries moves later entries into the 16 that count). The file is written beside and moved
  into place, then read back; the Control Center says that the reader is marked only when it
  reads back so, and otherwise that the marking was not saved and why. The marking takes
  effect at the device's next start.

**What apps see.** With a marked reader present when the system server starts,
`android.hardware.nfc` is reported and `NfcAdapter.getDefaultAdapter` returns an adapter;
otherwise it is null, Android's answer for a device without NFC. `isEnabled()` is true
while a marked reader is present (an AppContainer app cannot ask the Smart Card service
and knows only that the adapter exists). `enableReaderMode` (with `FLAG_READER_NFC_A` or
`_NFC_B`) and `enableForegroundDispatch` need `android.permission.NFC` and poll only while
the activity that enabled them is resumed. Cards whose PC/SC answer is a PC/SC Part 3
ISO/IEC 14443-4 ATR or a Calypso ATR become `Tag`s with `android.nfc.tech.IsoDep` only:
the answer does not say whether the card used Type A or Type B, so no `NfcA`/`NfcB` is
claimed. The id is what the reader reports (UID or PUPI), empty when it reports none.
Storage cards (MIFARE, FeliCa, ISO 15693), contact cards and unknown answers are never
connected or delivered. `IsoDep.transceive` returns the card's whole answer: over T=0
Gesher fetches it with GET RESPONSE (61xx) and repeats a command with the length 6Cxx
names. Class FF APDUs (executed by the reader, not the card) and APDUs longer than 261
bytes are refused with an IOException; a card that left is a TagLostException.
`IsoDep.setTimeout` is recorded for `getTimeout` (0 until set); the reader's own timing
applies, as PC/SC gives no portable bound for one exchange. Card emulation, Beam, NDEF
tags and the other technologies are not available.

**Connections.** Gesher connects to a card exclusively and resets it when the tag is
released (reader mode stops, the activity pauses, or a newer card replaces it). Windows'
own clients connect to every card that arrives (the Smart Card Device Enumeration service,
whose device node plays the device-arrival sound, and Certificate Propagation probe it and
may reset it when done), so for 1.5 s after a card arrives a refused exclusive connection
is retried every 100 ms rather than settled for shared. When another client still holds a
shared connection to the card after that (a vendor's security service that keeps every
card), it connects shared instead: each APDU, with the GET RESPONSE exchanges that carry
its answer, runs in one PC/SC transaction, and the card is released without a reset.
Between two of an app's APDUs another client may still send its own commands.

**Where PC/SC is called.** The unprotected runtime's app process (the desktop user's own)
calls winscard itself. An app in an AppContainer never does: `WindowsNfc` opens an NFC
connection to binderd (`binder_endpoint::OpenNfc`), which authenticates the process and
asks the system server (`ProtectedNfcPolicy`: the current installation, `android.permission.NFC`,
the top resumed activity in the foreground Windows process) before the session starts and
while it lasts. The PC/SC work runs in the closed desktop-user media host
(`desktop_media_host.cc`, kind 8), with the markings the authority read from the desktop
resources snapshot. binderd itself links no Smart Card code. A refusal ends the session
and releases the card. Only reader-mode operations cross the pipe: no reader name,
`SCardControl`, class FF APDU or PC/SC handle.

The private system server runs under the protected runtime's service identity, which the
Smart Card service refuses (`SCardEstablishContext`: `ERROR_ACCESS_DENIED`). For
`android.hardware.nfc` it therefore asks the same desktop-user host, through binderd
(`binder_endpoint::OpenNfcReaderQuery`, the system-server role only), how many readers the
user's markings count as NFC: only that number (at most 64) comes back, and no card is
connected. Its log says `nfc: the desktop host counts N NFC reader(s)`, or
`nfc: the desktop host did not count NFC readers: 0x...` when the host did not answer
(no feature then). An application process never asks the Smart Card service itself.
The `nfc-readers` file must be UTF-8 (or ASCII); a file the runtime cannot read (UTF-16,
for example) marks no reader.

The protected binderd keeps no readable log, so a refused session reaches the app's own
log as a reason code, `nfc: reader mode not started: 0x80040A0n (reason)`
(`compat/devices/nfc/nfc_refusal.h`): 01 the process did not authenticate, 02 not an
isolated application, 03 a second session or 16 open, 04 no desktop media host, 05 the
system server attached no capture policy channel, 06 that channel failed and was
dropped, 07 the system server's policy refused (`ProtectedNfcPolicy` logs the failed
condition in `system_server.logcat` under the tag `Nfc`), 08 the process is gone, 09 the
app's window is not Windows' foreground window.

The foreground is split between two checks: the system server's policy requires the top
resumed activity, and the desktop host requires that the foreground window belongs to the
exact process binderd authenticated for the session (binderd passes its id and holds a
handle to it, so the id cannot be reused while the session lasts); a window the app's
window owns (its root owner is the app's) counts as the app's. The protected system
server's AppContainer cannot make the second check itself: it may not open another
container's process. The start needs the foreground; while the session lasts, the broker
(`brokered_nfc.h`) ignores a moment without it shorter than 1 s (activation moving), and
while the app holds a card it was given in the foreground it may finish with that card
for 15 s after the foreground was last seen, so a read the user started is not cut in the
middle; a new card is never delivered without the foreground. When the session ends while
a command waits, the host answers that command with the reason (09, 08, or
E_ACCESSDENIED for the system server's policy), which `IsoDep.transceive` reports as a
TagLostException and the app's log shows as `nfc: transceive failed: 0x80040A09 (...)` and
`Reader mode interrupted: 0x80040a09`, followed by `nfc: Windows' foreground window is
process N's (class "...", root owner's process M), this process is P`: which window had
the foreground, by process id and class name only.

**Tests.** `nfc_reader_test` (reader logic over a backend defined in the test),
`nfc_broker_test` (sessions and the broker wire over a real Windows pipe),
`desktop_media_host_test` (the production host refuses the NFC kind without the policy),
`NfcReaderModeContractTest` (the Android contracts over a Java backend defined in the
test), `PackageServiceQueriesTest` (the feature follows the readers) and
`tests/windows/shell/NfcReaderMarkingChecks.ps1` (the Control Center's reading, editing and
writing of the `nfc-readers` file and its offer, against a temporary file, with the reader
list and dialogs as stand-ins). No fake backend is linked into Gesher or selectable at run
time. `nfc_reader_probe` (manual, read-only by default) exercises the production backend
on a real PC.

## Speech recognition

`SpeechRecognizer` delegates to an installed, enabled, exported Android
`RecognitionService`. The provider declares the `android.speech.RecognitionService`
action. Apps that discover providers should declare the corresponding package
visibility query, as on Android. An app can select an explicit component with
`SpeechRecognizer.createSpeechRecognizer(context, component)`.

The default recognizer reads `Settings.Secure.VOICE_RECOGNITION_SERVICE`. To seed
an unset default, install the provider APK and start the Gesher device with
`GESHER_SPEECH_RECOGNIZER=package.name/.ProviderClass` in the host environment.
This setting requires secure-settings write permission when changed by an Android
caller. The selected provider must still be installed and enabled when bound.
The on-device factory requires an on-device provider configured in the platform
resources. An installed recognizer alone does not establish offline capability.

The installed provider supplies audio handling, recognition, languages and model
download behavior. Gesher forwards requests and preserves the calling app's audio
attribution. A missing provider or timed-out bind produces an API error. If an
active provider disconnects, the current operations fail and a new operation may
reconnect. Destroying the recognizer or losing its app process releases the
provider binding and cancels active listening.

Gesher's own provider, Gesher Speech Recognition (`com.gesher.stt`), is installed when
Windows has SAPI 5 recognizers and becomes the unset default; see
[speech-recognition.md](speech-recognition.md).

`tools/test_speech_recognition.py --help` describes the host fixtures. The Windows
framework-fixes track also runs them under ART. The fixtures exercise the broker and
public client with controlled providers. A packaged provider and physical audio
workflow require separate qualification.

## Status and next steps

- Surfaces continuation verified: ci 40307919084 attempt 2 at b1b59a6,
  both Windows summaries `0 test(s) failed`, package and both e2e jobs green.
  Legacy and Camera2 previews into SurfaceView/TextureView and the cross-
  process Gesher Camera Bitmap thumbnail pass. Attempt 1's only failure was
  the known wrong.host.badssl.com timeout on Windows 2025. Later GL/hardware
  contracts belong to surfaces2 (ADR 0063); real camera hardware is untested.
- The following continuation notes record earlier runs, superseded by that
  full combined verification.
- Continuation (2026-10-26): ci 40291437446 at 025fda1 passed windows-2022,
  package and e2e. windows-2025 ended with one locale test failure: the restored
  locale and HandlesActivity callback #2 are present, but Set-Culture's own
  broadcast finishes the test activity before the explicit WM_SETTINGCHANGE
  send returns. Updated 49-locale to accept that completed callback while still
  requiring the restored locale, first day and hour cycle. This test fix is
  not yet CI-verified; all remaining surfaces scope below stays open.
- Running: ci 40297011754 at b8d6752, after merging integration a98dda9.
  framework.yml keeps both surfaceapp and winapp build/copy lines.
- That run passed windows-2025/package/e2e; windows-2022 failed only the known
  badssl timeout. All surfaces checks pass there. Merged integration 8b1b09d
  (native2), and expanded e2e to both Windows runners to verify TIC-80.
  ci 40302030881 verifies the combined surfaces checks on both runners and
  TIC-80 in both e2e jobs (`0 unexpected failures`). Windows 2022 ends with
  `0 test(s) failed`; Windows 2025 fails only the known badssl connection
  timeout. Removed TIC-80's knownFailure and require a fresh full green run.

### Done and verified
- **hwsvc2 track, ci run 40214264956 at aaa1f90** (ADR 0051; every job green,
  both runners; see docs/services.md "Status and next steps (hwsvc2)"):
  - `PASS  devices: camera (single process): the legacy android.hardware.Camera over GESHER_CAMERA_TEST's camera: info, parameters, a 320x240 NV21 preview into callback buffers, autoFocus, takePicture (shutter, raw, JPEG), release`
  - the same on the Gesher device
  - `PASS  devices: camera (Gesher device): ACTION_IMAGE_CAPTURE resolves to Gesher Camera (installed by the device as the PC has a camera); without EXTRA_OUTPUT it answers RESULT_OK (thumbnail: none), with it it writes a 640x480 JPEG to the caller's provider's content URI`
  - `PASS  devices: geocoder: Windows.Services.Maps without a map service key answers InvalidCredentials (Geocoder stays absent: isPresent false, IOException)`
  - Still open: preview into SurfaceView/TextureView (no native window for their
    child surfaces); the thumbnail Bitmap across processes (Gesher's hwui has no
    Bitmap parcel natives: graphics track).- **CI run 40142590418** (ci at f62f1aa, merged with origin/phase4/integration
  at 6751717; every job green: test on windows-2022 and windows-2025, package,
  e2e): location, sensors and cameras, single process and on the Gesher device.
  The devices checks, the same on both runners:
  - `PASS  devices: location (single process): LocationManager from framework-location, the gps/network/fused/passive providers, no geocoder`
  - `PASS  devices: location (single process): a test provider in gps' place: requestLocationUpdates to a listener and a PendingIntent, getLastKnownLocation, getCurrentLocation, removeUpdates`
  - `PASS  devices: location (single process): provider disabled and enabled reach the listener; nothing after removeUpdates(listener)`
  - `PASS  devices: location (single process): fused as apps without Play services ask (LocationRequest, an Executor), test providers removed, Geocoder throws IOException`
  - `PASS  devices: location (single process): Windows.Devices.Geolocation answers: access denied, status not initialized; network provider: disabled (Windows gives this program no location)`
  - `PASS  devices: sensors (single process): SystemSensorManager over Windows.Devices.Sensors; no sensors here, an empty list, registerListener false (accelerometer: none, gyrometer: none, magnetometer: none, light: none, orientation: none)`
  - `PASS  devices: camera (single process): CameraManager over Media Foundation; no camera here (Media Foundation: 0 video capture devices): an empty id list, openCamera throws, legacy Camera none, no ACTION_IMAGE_CAPTURE activity`
  - `PASS  devices: sensors (single process): GESHER_SENSOR_TEST's accelerometer and light sensor through SystemSensorManager: the list, events on a Handler, flush, unregisterListener`
  - `PASS  devices: camera (single process): GESHER_CAMERA_TEST's camera through Camera2: characteristics, openCamera, a session, repeating preview into a YUV ImageReader, a JPEG still capture, close`
  - `PASS  devices: camera (single process): the test camera's frames through Media Foundation: test camera (GESHER_CAMERA_TEST) as a Media Foundation media source, 2 YUY2 sizes; opened at 640x480 through Media Foundation (IMFSourceReader over the test media source, YUY2 to NV12)`
  - `PASS  devices: permissions (single process): without ACCESS_*_LOCATION LocationManager throws SecurityException; without CAMERA openCamera throws SecurityException`
  - the five location checks, the test-sensor check and both camera checks
    again on the Gesher device (location service in the system server, the
    app in its own process, `media.camera` in the app's process).
- Earlier: ci run 40134370867 (location and sensors, both runners).
- The runners deny desktop apps the location (RequestAccessAsync: Denied):
  the WinRT calls themselves work and fail cleanly there. On a Windows 11 PC
  with location on, the same code gets a position (Wi-Fi/IP, checked by hand
  with a probe of location_win.cc: accuracy 20 km, source IP address).

### Not verified (no hardware on the runners)
- A real camera: device enumeration and activation, the Frame Server and
  driver, MJPG decoding, the camera privacy setting, real exposure/timing
  (see Cameras above). The source reader, its YUY2-to-NV12 processing, sample
  copying and everything above are what a real camera uses too, and are
  checked.
- Real sensors' value conversion (checked against the SDK's definitions only).
- A real position from Windows in CI (by hand only).

### Next steps (beyond the brief)
1. Preview into SurfaceView/TextureView once the graphics stack gives them a
   native window.
2. (Done by hwsvc2: Gesher Camera, the legacy android.hardware.Camera.) Bitmap
   parcelling in hwui, so Gesher Camera's thumbnail reaches the caller.
3. A virtual camera (MFCreateVirtualCamera) where Frame Server is available.

### Open problems, dead ends ruled out
- Windows.Devices.Sensors' classes all activate on the runners (their statics
  interfaces resolve) and `GetDefault` answers null: there are no sensors to
  read values from.
- The local llvm-mingw (scratch) syntax-checks compat/devices against AOSP's
  headers without building AOSP; CI builds it.
- CameraManager's getRotationOverride walks ActivityManager.getAppTasks():
  Gesher's ActivityTaskManagerService answers an empty list (it answered null).
- android.media.PublicFormatUtils' natives come from libui's PublicFormat.cpp,
  which Gesher does not build: camera_frames.cc maps the formats itself.
