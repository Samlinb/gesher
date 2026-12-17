// Gesher: the Windows side of the device-state system services (devsvc track,
// docs/services.md "Device services", docs/decisions/0038-devsvc-windows-backed-services.md):
// the system server's alarm, job scheduler, clipboard, notification and power
// services keep Android's semantics in Java (com.gesher.server) and ask
// Windows through these functions. The JNI side is devsvc_natives.cc
// (com.gesher.server.WindowsHost).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gesher {
namespace devsvc {

// What the event window saw since the last WaitEvents (a bit set).
enum Event : unsigned {
  kClipboard = 1u << 0,       // WM_CLIPBOARDUPDATE (AddClipboardFormatListener)
  kTimeChanged = 1u << 1,     // WM_TIMECHANGE: the clock or the time zone was set
  kResumed = 1u << 2,         // WM_POWERBROADCAST PBT_APMRESUMEAUTOMATIC/RESUMESUSPEND
  kPowerStatus = 1u << 3,     // WM_POWERBROADCAST PBT_APMPOWERSTATUSCHANGE (AC, battery)
  kSuspending = 1u << 4,      // WM_POWERBROADCAST PBT_APMSUSPEND
  kSettingChanged = 1u << 5,  // WM_SETTINGCHANGE (time zone, regional settings...)
  kDisplayState = 1u << 7,   // GUID_SESSION_DISPLAY_STATUS (on/off/dimmed)
  kToastActivated = 1u << 6,  // a toast this process showed was clicked (see PopActivation)
};

// Starts the event thread: a hidden top-level window (message-only windows get
// no broadcasts such as WM_TIMECHANGE and WM_POWERBROADCAST) listening to the
// clipboard. Idempotent; returns the window's HWND as an integer (the tests
// send it WM_TIMECHANGE by handle: FindWindow from another window station or
// desktop does not see it), 0 if the window could not be made.
unsigned long long StartEvents();

// Waits up to `timeout_ms` (negative: forever) for events; returns and clears
// the set that arrived (0 on a time-out).
unsigned WaitEvents(int timeout_ms);

// The oldest toast activation not yet taken: the app id, tag and group of the
// toast and the arguments of what was clicked. False when there is none.
bool PopActivation(std::u16string* app_id, std::u16string* tag, std::u16string* group,
                   std::u16string* arguments);

// --- clipboard -----------------------------------------------------------------------
// CF_UNICODETEXT; false if the clipboard has no text (or could not be opened).
bool ClipboardText(std::u16string* text);
// The fragment of the "HTML Format" (CF_HTML) data, as UTF-16; false if none.
bool ClipboardHtml(std::u16string* html);
// Replaces the clipboard's contents with `text` (CF_UNICODETEXT) and, when not
// empty, `html` as CF_HTML on the shared owned OLE STA. Text presence is
// explicit: absent text plus absent HTML clears; present empty text remains text.
bool SetClipboard(const std::u16string& text, const std::u16string& html,
                  uint32_t* written_sequence = nullptr, bool has_text = true);
// GetClipboardSequenceNumber.
uint32_t ClipboardSequence();
// Stable foreground process identity (native creation FILETIME), false if unknown.
// On failure `stage` names the step and `error` its Windows error, for diagnostics.
bool ForegroundProcess(uint32_t* pid, uint64_t* created, const char** stage = nullptr,
                       unsigned long* error = nullptr);
// The server's Windows session: 0 unlocked, 1 locked, -1 unknown. Windows 10+.
int SessionLockState();
// True only after Windows reports this session locked, never just request submission.
bool LockWorkstation();
// Actual Win32 main-class role, captured during native registration; apps cannot lock.
bool DeviceAdminServer();

// --- alarms ----------------------------------------------------------------------------
// Waits until the wall clock reaches `utc_ms` (milliseconds since 1970, a
// waitable timer: it follows clock changes and fires after a resume if the time
// passed while Windows slept; with `wakeup` it may wake Windows from sleep, if
// wake timers are allowed), until AlarmKick, or for at most `timeout_ms`.
// Returns 0 (the time came), 1 (kicked) or 2 (time-out).
int AlarmWait(int64_t utc_ms, bool wakeup, int timeout_ms);
void AlarmKick();

// --- power ------------------------------------------------------------------------------
// GetSystemPowerStatus: AC line status (0 off, 1 on, 255 unknown), battery flag
// (bits: 1 high, 2 low, 4 critical, 8 charging, 128 no battery; 255 unknown),
// battery percent (255 unknown), system status flag (1: battery saver on).
bool PowerStatus(int out[4]);
// HKCU AppsUseLightTheme: 0 dark, 1 light, -1 unknown/unreadable.
int AppsUseLightTheme();
// A power request for the process (PowerCreateRequest/PowerSetRequest, shown by
// `powercfg /requests` with `reason`): `system` keeps Windows from sleeping,
// `display` the display on. Both false clears it.
bool KeepAwake(const std::u16string& reason, bool system, bool display);
// Milliseconds since the user's last input (GetLastInputInfo).
uint32_t IdleMillis();
// Continuous observed session display-off time without input; zero if active/unknown.
uint64_t JobIdleMillis();
// GUID_SESSION_DISPLAY_STATUS: -1 unknown, 0 off, 1 on, 2 dimmed.
int SessionDisplayState();
// The network list manager's view: bit 0 connected, bit 1 internet, bit 2 the
// internet connection is metered (not unrestricted). -1 if it cannot tell.
int NetworkState();

// --- hardware behind system features (devsvc_hardware.cc, docs/system-features.md) ----
// What PackageManagerService reports as hardware features is what these see when
// the system server starts; each is read from Windows, never assumed.
// Simultaneous contacts of a ready touch digitizer (GetSystemMetrics: SM_DIGITIZER
// has NID_READY and NID_INTEGRATED_TOUCH or NID_EXTERNAL_TOUCH, then
// SM_MAXIMUMTOUCHES); 0 without one. Pen-only digitizers do not count.
int TouchContacts();
// Audio render endpoints that are active or unplugged (IMMDeviceEnumerator::
// EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE | DEVICE_STATE_UNPLUGGED)): the
// device's speakers and output jacks, an unplugged one being a jack with nothing in it
// (CDD 7.8.2 counts an audio output port). The audio engine's WASAPI sink plays to the
// default one and picks up a jack once something is plugged in. Disabled and removed
// endpoints do not count. -1 if Windows' audio endpoint service cannot be asked.
int AudioRenderEndpoints();
// Hardware wired Ethernet interfaces (GetIfTable2: IF_TYPE_ETHERNET_CSMACD on
// NdisPhysicalMedium802_3 with the HardwareInterface flag), connected or not;
// Bluetooth PAN, Wi-Fi and virtual adapters do not count. -1 if the table cannot
// be read.
int EthernetInterfaces();

// --- time zone --------------------------------------------------------------------------
// The Windows time zone's key name ("Israel Standard Time"); empty if unknown.
std::u16string TimeZoneKeyName();
// The IANA id of a Windows time zone (Windows' icu.dll: CLDR windowsZones); empty if
// unknown or without icu.dll.
std::u16string IanaZone(const std::u16string& windows_id);

// --- device name -------------------------------------------------------------------------
// Windows' computer name, as Settings > System > About shows it (the physical DNS
// host name, gesher/device_identity.h); empty if Windows gives none.
std::u16string ComputerName();

// --- toasts -----------------------------------------------------------------------------
// Shows the toast `xml` for the AppUserModelID `app_id` with `tag` and `group`
// (one replacing an earlier with the same tag and group): its popup suppressed
// with `suppress_popup`, high priority with `high`. Clicks come back as
// kToastActivated events while this process runs. Returns S_OK or the HRESULT
// that failed.
long ShowToast(const std::u16string& app_id, const std::u16string& tag,
               const std::u16string& group, const std::u16string& xml, bool suppress_popup,
               bool high);
// Removes the toast from the screen and from the notification center.
long RemoveToast(const std::u16string& app_id, const std::u16string& tag,
                 const std::u16string& group);
long RemoveToastIfLaunch(const std::u16string& app_id, const std::u16string& tag,
                         const std::u16string& group, const std::u16string& launch);
// Removes every toast of `app_id`.
long ClearToasts(const std::u16string& app_id);
// HKCU\Software\Classes\AppUserModelId\<app_id>: DisplayName and IconUri, which
// name and picture the app's toasts when it has no Start menu shortcut (an
// empty `icon` leaves IconUri out).
long RegisterAppId(const std::u16string& app_id, const std::u16string& display_name,
                   const std::u16string& icon);
long UnregisterAppId(const std::u16string& app_id);

// Gesher's toast activator (ADR 0051, devsvc_activator.c): this process's class
// object for it, single use (a launcher started by COM) or for every click (the
// system server); clicks come back as kToastActivated events. RegisterAppId
// names it as the app id's CustomActivator when it is registered as a local
// server (HKCU or HKLM Software\Classes\CLSID\{...}\LocalServer32: the installer).
extern const char16_t kToastActivatorClsid[];
long RegisterActivator(bool single_use);
void RevokeActivator();

// GetFullPathNameW: a drive-less path ("\\a\\b") made absolute on the current drive.
std::u16string FullPath(const std::u16string& path);

// ShellExecuteW: opens an external URL with the user's default browser / handler.
bool OpenUrl(const std::u16string& url);

// IFileOpenDialog: native Windows folder picker dialog.
std::u16string PickFolder(const std::u16string& title);

// IFileOpenDialog: native Windows file picker dialog.
std::u16string PickFile(const std::u16string& title);

// Android SAF: mode 0=open, 1=create (IFileSaveDialog), 2=tree. The Java
// provider atomically creates a unique file after a save location is chosen;
// this dialog never overwrites. active is polled on the dialog's STA thread.
struct DocumentSelection {
  long error = 0;  // HRESULT; cancellation is an empty successful selection.
  std::vector<std::u16string> paths;
};
DocumentSelection PickDocuments(int mode, const std::u16string& title,
    const std::u16string& suggested_name, const std::u16string& initial_directory,
    const std::u16string& filter, const std::u16string& extension, bool multiple,
    bool local_only, uint32_t owner_pid, bool (*active)(void*), void* context);
// False includes an unavailable/unverifiable target. Follows reparse points and
// requires a resolved local volume and locally available data.
bool IsLocalDocument(const std::u16string& path);

// Modal Win32 preview dialog for adjusting zoom and pan of a selected camera image
// (CameraSourceService / CameraImageSource).
struct CameraImageFraming {
  bool available = false;  // false: non-interactive desktop or decode failure -> caller uses default.
  bool confirmed = false;  // true: user accepted; false (when available): user cancelled.
  float scale = 1.0f;      // zoom relative to fit-to-frame (0.30..2.50 in UI; clamped 0.30..3.00).
  float offset_x = 0.0f;   // horizontal pan in camera frame widths (-1.0..1.0).
  float offset_y = 0.0f;   // vertical pan in camera frame heights (-1.0..1.0).
};
CameraImageFraming FrameCameraImage(const std::u16string& title, const std::u16string& path,
    int frame_width, int frame_height, uint32_t owner_pid, bool (*active)(void*), void* context);

}  // namespace devsvc
}  // namespace gesher
