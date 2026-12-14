// Gesher: the Windows side of the device-state system services (devsvc track);
// see devsvc_win32.h. Toasts (WinRT) are devsvc_toast.c's.

#include "devsvc_win32.h"
#include "toast_identity.h"
#include "../windows/clipboard_publication.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "../windows/dialog_owner.h"
#include <objbase.h>
#include <oleauto.h>
#include <netlistmgr.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlobj.h>

#include "devsvc_toast.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <new>
#include <string>
#include <utility>

#include <gesher/device_identity.h>

namespace gesher {
namespace devsvc {
namespace {

const wchar_t* W(const std::u16string& s) { return reinterpret_cast<const wchar_t*>(s.c_str()); }

std::u16string U16(const wchar_t* s, size_t n) {
  return std::u16string(reinterpret_cast<const char16_t*>(s), n);
}

std::u16string U16(const wchar_t* s) { return s ? U16(s, wcslen(s)) : std::u16string(); }



std::u16string FromUtf8(const char* s, size_t len) {
  if (len == 0) return std::u16string();
  int n = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0);
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(len), out.data(), n);
  return U16(out.data(), out.size());
}

// --- the event window ---------------------------------------------------------------

struct Activation {
  std::u16string app_id, tag, group, arguments;
};

SRWLOCK g_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_cond = CONDITION_VARIABLE_INIT;
unsigned g_pending = 0;                // guarded by g_lock
std::deque<Activation> g_activations;  // guarded by g_lock
HWND g_window = nullptr;
INIT_ONCE g_events_once = INIT_ONCE_STATIC_INIT;
// GUID_SESSION_DISPLAY_STATUS: this process runs in the Android apps' Windows
// session. A still image / idle keyboard with the display on is not device idle.
constexpr GUID kSessionDisplayStatus = {
    0x2b84c20e, 0xad23, 0x4ddf, {0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5}};
int g_session_display_state = -1;      // guarded by g_lock; unknown remains distinct
uint64_t g_display_off_since = 0;      // GetTickCount64 (elapsed, including suspend)

void Post(unsigned events) {
  AcquireSRWLockExclusive(&g_lock);
  g_pending |= events;
  ReleaseSRWLockExclusive(&g_lock);
  WakeAllConditionVariable(&g_cond);
}

LRESULT CALLBACK EventProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CLIPBOARDUPDATE:
      Post(kClipboard);
      return 0;
    case WM_TIMECHANGE:
      Post(kTimeChanged);
      return 0;
    case WM_SETTINGCHANGE:
      Post(kSettingChanged);
      return 0;
    case WM_POWERBROADCAST:
      switch (wp) {
        case PBT_POWERSETTINGCHANGE: {
          const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
          if (setting != nullptr && setting->DataLength == sizeof(DWORD)
              && IsEqualGUID(setting->PowerSetting, kSessionDisplayStatus)) {
            DWORD state = 0;
            std::memcpy(&state, setting->Data, sizeof(state));
            AcquireSRWLockExclusive(&g_lock);
            int observed = state <= 2 ? static_cast<int>(state) : -1;
            if (observed == 0 && g_session_display_state != 0) g_display_off_since = GetTickCount64();
            g_session_display_state = observed; // Dimmed (2) remains interactive.
            ReleaseSRWLockExclusive(&g_lock);
            Post(kDisplayState);
          }
          break;
        }
        case PBT_APMRESUMEAUTOMATIC:
        case PBT_APMRESUMESUSPEND:
          Post(kResumed);
          break;
        case PBT_APMSUSPEND:
          Post(kSuspending);
          break;
        case PBT_APMPOWERSTATUSCHANGE:
          Post(kPowerStatus);
          break;
        default:
          break;
      }
      return TRUE;
    default:
      return DefWindowProcW(hwnd, msg, wp, lp);
  }
}

DWORD WINAPI EventThread(void* ready) {
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = EventProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"GesherDeviceServices";
  RegisterClassExW(&wc);
  // A top-level window that is never shown: message-only windows get no
  // broadcasts (WM_TIMECHANGE, WM_POWERBROADCAST, WM_SETTINGCHANGE).
  HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName,
                              L"Gesher device services", WS_POPUP, 0, 0, 0, 0, nullptr,
                              nullptr, wc.hInstance, nullptr);
  HPOWERNOTIFY display_notification = nullptr;
  if (hwnd != nullptr) {
    AddClipboardFormatListener(hwnd);
    display_notification = RegisterPowerSettingNotification(
        hwnd, &kSessionDisplayStatus, DEVICE_NOTIFY_WINDOW_HANDLE);
  }
  g_window = hwnd;
  SetEvent(static_cast<HANDLE>(ready));
  if (hwnd == nullptr) return 1;
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  if (display_notification != nullptr) UnregisterPowerSettingNotification(display_notification);
  return 0;
}

BOOL CALLBACK StartOnce(PINIT_ONCE, void*, void**) {
  HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE thread = CreateThread(nullptr, 0, EventThread, ready, 0, nullptr);
  if (thread != nullptr) {
    WaitForSingleObject(ready, 10000);
    CloseHandle(thread);
  }
  CloseHandle(ready);
  return TRUE;
}

// --- COM ---------------------------------------------------------------------------

template <typename T>
class Ref {
 public:
  Ref() = default;
  ~Ref() { reset(); }
  Ref(const Ref&) = delete;
  Ref& operator=(const Ref&) = delete;
  T** put() {
    reset();
    return &p_;
  }
  void** put_void() { return reinterpret_cast<void**>(put()); }
  T* get() const { return p_; }
  T* operator->() const { return p_; }
  void reset() {
    if (p_ != nullptr) p_->Release();
    p_ = nullptr;
  }

 private:
  T* p_ = nullptr;
};

// COM in the multithreaded apartment on every thread that calls in (the system
// server's binder threads); never torn down.
HRESULT EnsureCom() {
  thread_local HRESULT hr = [] {
    HRESULT r = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // A thread already in an apartment (RPC_E_CHANGED_MODE) can still call.
    return r == RPC_E_CHANGED_MODE ? S_OK : r;
  }();
  return FAILED(hr) ? hr : S_OK;
}

// --- networks -----------------------------------------------------------------------

// {DCB00C01-570F-4A9B-8D69-199FDBA5723B}, {DCB00000-...}, {DCB00008-...}
const GUID kClsidNetworkListManager = {0xDCB00C01, 0x570F, 0x4A9B,
                                       {0x8D, 0x69, 0x19, 0x9F, 0xDB, 0xA5, 0x72, 0x3B}};
const GUID kIidNetworkListManager = {0xDCB00000, 0x570F, 0x4A9B,
                                     {0x8D, 0x69, 0x19, 0x9F, 0xDB, 0xA5, 0x72, 0x3B}};
const GUID kIidNetworkCostManager = {0xDCB00008, 0x570F, 0x4A9B,
                                     {0x8D, 0x69, 0x19, 0x9F, 0xDB, 0xA5, 0x72, 0x3B}};

// --- alarms ---------------------------------------------------------------------------

HANDLE AlarmTimer() {
  static HANDLE h = CreateWaitableTimerW(nullptr, TRUE, nullptr);
  return h;
}

HANDLE AlarmKickEvent() {
  static HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  return h;
}

SRWLOCK g_power_lock = SRWLOCK_INIT;
HANDLE g_power_request = nullptr;  // guarded by g_power_lock

bool OpenClipboardRetrying() {
  for (int i = 0; i < 20; i++) {
    if (OpenClipboard(g_window)) return true;
    Sleep(10);  // another process has it open
  }
  return false;
}

}  // namespace

// --- events ---------------------------------------------------------------------------

unsigned long long StartEvents() {
  InitOnceExecuteOnce(&g_events_once, StartOnce, nullptr, nullptr);
  return reinterpret_cast<unsigned long long>(g_window);
}

unsigned WaitEvents(int timeout_ms) {
  AcquireSRWLockExclusive(&g_lock);
  if (g_pending == 0) {
    ULONGLONG start = GetTickCount64();
    while (g_pending == 0) {
      DWORD wait = INFINITE;
      if (timeout_ms >= 0) {
        ULONGLONG spent = GetTickCount64() - start;
        if (spent >= static_cast<ULONGLONG>(timeout_ms)) break;
        wait = static_cast<DWORD>(timeout_ms - spent);
      }
      if (!SleepConditionVariableSRW(&g_cond, &g_lock, wait, 0) &&
          GetLastError() == ERROR_TIMEOUT) {
        break;
      }
    }
  }
  unsigned events = g_pending;
  g_pending = 0;
  ReleaseSRWLockExclusive(&g_lock);
  return events;
}

bool PopActivation(std::u16string* app_id, std::u16string* tag, std::u16string* group,
                   std::u16string* arguments) {
  AcquireSRWLockExclusive(&g_lock);
  bool any = !g_activations.empty();
  if (any) {
    Activation a = std::move(g_activations.front());
    g_activations.pop_front();
    *app_id = std::move(a.app_id);
    *tag = std::move(a.tag);
    *group = std::move(a.group);
    *arguments = std::move(a.arguments);
  }
  ReleaseSRWLockExclusive(&g_lock);
  return any;
}


}  // namespace devsvc
}  // namespace gesher

// devsvc_toast.c's Activated handler: a click, queued for WaitEvents' callers.
extern "C" void gesher_toast_activated(const wchar_t* app_id, const wchar_t* tag,
                                       const wchar_t* group, const wchar_t* arguments) {
  using namespace gesher::devsvc;
  Activation a;
  a.app_id = U16(app_id);
  a.tag = U16(tag);
  a.group = U16(group);
  a.arguments = U16(arguments);
  AcquireSRWLockExclusive(&g_lock);
  g_activations.push_back(std::move(a));
  g_pending |= kToastActivated;
  ReleaseSRWLockExclusive(&g_lock);
  WakeAllConditionVariable(&g_cond);
}

namespace gesher {
namespace devsvc {

// --- clipboard ------------------------------------------------------------------------

bool ClipboardText(std::u16string* text) {
  if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboardRetrying()) return false;
  bool ok = false;
  HANDLE h = GetClipboardData(CF_UNICODETEXT);
  if (h != nullptr) {
    const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h));
    if (p != nullptr) {
      size_t max = GlobalSize(h) / sizeof(wchar_t);
      size_t n = 0;
      while (n < max && p[n] != L'\0') n++;
      *text = U16(p, n);
      ok = true;
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return ok;
}

namespace {

UINT HtmlFormat() {
  static UINT f = RegisterClipboardFormatW(L"HTML Format");
  return f;
}

long HeaderNumber(const std::string& data, const char* name) {
  size_t at = data.find(name);
  if (at == std::string::npos) return -1;
  return std::strtol(data.c_str() + at + std::strlen(name), nullptr, 10);
}

// CF_HTML around a fragment (UTF-8; the offsets count its bytes).


}  // namespace

bool ClipboardHtml(std::u16string* html) {
  UINT format = HtmlFormat();
  if (format == 0 || !IsClipboardFormatAvailable(format) || !OpenClipboardRetrying()) {
    return false;
  }
  bool ok = false;
  HANDLE h = GetClipboardData(format);
  if (h != nullptr) {
    const char* p = static_cast<const char*>(GlobalLock(h));
    if (p != nullptr) {
      size_t size = GlobalSize(h);
      size_t n = 0;
      while (n < size && p[n] != '\0') n++;
      std::string data(p, n);
      GlobalUnlock(h);
      long start = HeaderNumber(data, "StartFragment:");
      long end = HeaderNumber(data, "EndFragment:");
      if (start >= 0 && end >= start && static_cast<size_t>(end) <= data.size()) {
        *html = FromUtf8(data.data() + start, static_cast<size_t>(end - start));
        ok = true;
      }
    }
  }
  CloseClipboard();
  return ok;
}

bool SetClipboard(const std::u16string& text, const std::u16string& html,
                  uint32_t* written_sequence, bool has_text) {
  return windows::PublishClipboard(text, has_text, html, nullptr, 0, written_sequence);
}

uint32_t ClipboardSequence() { return GetClipboardSequenceNumber(); }

// --- alarms ---------------------------------------------------------------------------

int AlarmWait(int64_t utc_ms, bool wakeup, int timeout_ms) {
  HANDLE timer = AlarmTimer();
  HANDLE kick = AlarmKickEvent();
  if (timer == nullptr || kick == nullptr) {
    Sleep(timeout_ms > 0 ? static_cast<DWORD>(timeout_ms) : 0);
    return 2;
  }
  // FILETIME: 100 ns units since 1601; positive: an absolute (wall clock) time.
  const int64_t kEpochDeltaMs = 11644473600000LL;
  LARGE_INTEGER due;
  int64_t ms = utc_ms < 0 ? 0 : utc_ms;
  due.QuadPart = (ms + kEpochDeltaMs) * 10000LL;
  SetWaitableTimer(timer, &due, 0, nullptr, nullptr, wakeup ? TRUE : FALSE);
  HANDLE handles[2] = {timer, kick};
  DWORD r = WaitForMultipleObjects(2, handles, FALSE,
                                   timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms));
  CancelWaitableTimer(timer);
  if (r == WAIT_OBJECT_0) return 0;
  if (r == WAIT_OBJECT_0 + 1) return 1;
  return 2;
}

void AlarmKick() {
  HANDLE kick = AlarmKickEvent();
  if (kick != nullptr) SetEvent(kick);
}

// --- power ----------------------------------------------------------------------------

bool PowerStatus(int out[4]) {
  SYSTEM_POWER_STATUS s;
  if (!GetSystemPowerStatus(&s)) return false;
  out[0] = s.ACLineStatus;
  out[1] = s.BatteryFlag;
  out[2] = s.BatteryLifePercent;
  out[3] = s.SystemStatusFlag;
  return true;
}

bool KeepAwake(const std::u16string& reason, bool system, bool display) {
  AcquireSRWLockExclusive(&g_power_lock);
  if (g_power_request != nullptr) {
    PowerClearRequest(g_power_request, PowerRequestSystemRequired);
    PowerClearRequest(g_power_request, PowerRequestDisplayRequired);
    CloseHandle(g_power_request);
    g_power_request = nullptr;
  }
  bool ok = true;
  if (system || display) {
    std::wstring text(W(reason));
    REASON_CONTEXT context = {};
    context.Version = POWER_REQUEST_CONTEXT_VERSION;
    context.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    context.Reason.SimpleReasonString = text.data();
    HANDLE h = PowerCreateRequest(&context);
    if (h == INVALID_HANDLE_VALUE || h == nullptr) {
      ok = false;
    } else {
      if (system) ok &= PowerSetRequest(h, PowerRequestSystemRequired) != 0;
      if (display) ok &= PowerSetRequest(h, PowerRequestDisplayRequired) != 0;
      g_power_request = h;
    }
  }
  ReleaseSRWLockExclusive(&g_power_lock);
  return ok;
}

uint32_t IdleMillis() {
  LASTINPUTINFO info = {};
  info.cbSize = sizeof(info);
  if (!GetLastInputInfo(&info)) return 0;
  return GetTickCount() - info.dwTime;
}

int SessionDisplayState() {
  AcquireSRWLockShared(&g_lock);
  int state = g_session_display_state;
  ReleaseSRWLockShared(&g_lock);
  return state;
}

int AppsUseLightTheme() {
  DWORD value = 0;
  DWORD size = sizeof(value);
  LSTATUS status = RegGetValueW(HKEY_CURRENT_USER,
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
      L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size);
  return status == ERROR_SUCCESS && size == sizeof(value) && value <= 1
      ? static_cast<int>(value) : -1;
}

uint64_t JobIdleMillis() {
  AcquireSRWLockShared(&g_lock);
  bool off = g_session_display_state == 0;
  uint64_t since = g_display_off_since;
  ReleaseSRWLockShared(&g_lock);
  if (!off) return 0;
  uint64_t display_idle = GetTickCount64() - since;
  uint64_t input_idle = IdleMillis();
  return display_idle < input_idle ? display_idle : input_idle;
}

int NetworkState() {
  if (FAILED(EnsureCom())) return -1;
  Ref<INetworkListManager> nlm;
  if (FAILED(CoCreateInstance(kClsidNetworkListManager, nullptr, CLSCTX_ALL,
                              kIidNetworkListManager, nlm.put_void()))) {
    return -1;
  }
  int state = 0;
  VARIANT_BOOL b = VARIANT_FALSE;
  if (SUCCEEDED(nlm->IsConnected(&b)) && b != VARIANT_FALSE) state |= 1;
  b = VARIANT_FALSE;
  if (SUCCEEDED(nlm->IsConnectedToInternet(&b)) && b != VARIANT_FALSE) state |= 2;
  Ref<INetworkCostManager> cost;
  if (SUCCEEDED(nlm->QueryInterface(kIidNetworkCostManager, cost.put_void()))) {
    DWORD c = 0;
    if (SUCCEEDED(cost->GetCost(&c, nullptr)) &&
        c != NLM_CONNECTION_COST_UNKNOWN &&
        (c & NLM_CONNECTION_COST_UNRESTRICTED) == 0) {
      state |= 4;
    }
  }
  return state;
}

// --- time zone --------------------------------------------------------------------------

std::u16string TimeZoneKeyName() {
  DYNAMIC_TIME_ZONE_INFORMATION tz = {};
  if (GetDynamicTimeZoneInformation(&tz) == TIME_ZONE_ID_INVALID) return std::u16string();
  return U16(tz.TimeZoneKeyName);
}

std::u16string ComputerName() {
  std::string name = gesher::device_identity::ComputerName();
  return FromUtf8(name.data(), name.size());
}

std::u16string IanaZone(const std::u16string& windows_id) {
  // Windows' own ICU (icu.dll, Windows 10 1903 and later): CLDR's windowsZones, for the
  // "001" territory. Looked up at run time; empty without it.
  typedef int32_t(__cdecl * IdForWindowsId)(const char16_t* winid, int32_t len,
                                               const char* region, char16_t* id,
                                               int32_t capacity, int* status);
  static IdForWindowsId fn = [] {
    HMODULE m = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return m != nullptr ? reinterpret_cast<IdForWindowsId>(
                              reinterpret_cast<void*>(
                                  GetProcAddress(m, "ucal_getTimeZoneIDForWindowsID")))
                        : nullptr;
  }();
  if (fn == nullptr || windows_id.empty()) return std::u16string();
  char16_t id[128];
  int status = 0;  // U_ZERO_ERROR; failures are > 0
  int32_t n = fn(windows_id.c_str(), static_cast<int32_t>(windows_id.size()), nullptr, id,
                 static_cast<int32_t>(sizeof(id) / sizeof(id[0])), &status);
  if (status > 0 || n <= 0 || n >= 128) return std::u16string();
  return std::u16string(id, static_cast<size_t>(n));
}
// --- toasts -----------------------------------------------------------------------------

long ShowToast(const std::u16string& app_id, const std::u16string& tag,
               const std::u16string& group, const std::u16string& xml, bool suppress_popup,
               bool high) {
  HRESULT hr = EnsureCom();
  if (FAILED(hr)) return hr;
  return gesher_toast_show(W(app_id), W(tag), W(group), W(xml), suppress_popup ? 1 : 0,
                           high ? 1 : 0);
}

long RemoveToast(const std::u16string& app_id, const std::u16string& tag,
                 const std::u16string& group) {
  HRESULT hr = EnsureCom();
  if (FAILED(hr)) return hr;
  return gesher_toast_remove(W(app_id), W(tag), W(group));
}

long ClearToasts(const std::u16string& app_id) {
  HRESULT hr = EnsureCom();
  if (FAILED(hr)) return hr;
  return gesher_toast_clear(W(app_id));
}

long RemoveToastIfLaunch(const std::u16string& app_id, const std::u16string& tag,
                         const std::u16string& group, const std::u16string& launch) {
  if (!ValidToastIdentityArguments(app_id, tag, group, launch)) return E_INVALIDARG;
  HRESULT hr = EnsureCom();
  if (FAILED(hr)) return hr;
  return gesher_toast_remove_if_launch(W(app_id), W(tag), W(group), W(launch));
}

const char16_t kToastActivatorClsid[] = u"{C18D9445-A7F0-472E-985F-AC354EBEB660}";

namespace {

// Whether the activator is registered as a local server (the installer's key).
bool ActivatorInstalled() {
  std::wstring key = L"Software\\Classes\\CLSID\\";
  key += W(kToastActivatorClsid);
  key += L"\\LocalServer32";
  for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
    HKEY h = nullptr;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_QUERY_VALUE, &h) == ERROR_SUCCESS) {
      RegCloseKey(h);
      return true;
    }
  }
  return false;
}

}  // namespace

long RegisterAppId(const std::u16string& app_id, const std::u16string& display_name,
                   const std::u16string& icon) {
  std::wstring key = L"Software\\Classes\\AppUserModelId\\";
  key += W(app_id);
  HKEY h = nullptr;
  LONG r = RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0,
                           KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &h, nullptr);
  if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);
  r = RegSetValueExW(h, L"DisplayName", 0, REG_SZ, reinterpret_cast<const BYTE*>(W(display_name)),
                     static_cast<DWORD>((display_name.size() + 1) * sizeof(wchar_t)));
  if (r == ERROR_SUCCESS && !icon.empty()) {
    r = RegSetValueExW(h, L"IconUri", 0, REG_SZ, reinterpret_cast<const BYTE*>(W(icon)),
                       static_cast<DWORD>((icon.size() + 1) * sizeof(wchar_t)));
  }
  // Clicks go to Gesher's activator (also when no Gesher process runs) only where it
  // is registered; without it they reach the toast's Activated event while the system
  // server runs.
  if (r == ERROR_SUCCESS) {
    if (ActivatorInstalled()) {
      std::u16string clsid(kToastActivatorClsid);
      r = RegSetValueExW(h, L"CustomActivator", 0, REG_SZ,
                         reinterpret_cast<const BYTE*>(W(clsid)),
                         static_cast<DWORD>((clsid.size() + 1) * sizeof(wchar_t)));
    } else {
      RegDeleteValueW(h, L"CustomActivator");
    }
  }
  RegCloseKey(h);
  return r == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(r);
}

long RegisterActivator(bool single_use) {
  HRESULT hr = EnsureCom();
  if (FAILED(hr)) return hr;
  return gesher_activator_register(single_use ? 1 : 0);
}

void RevokeActivator() { gesher_activator_revoke(); }

long UnregisterAppId(const std::u16string& app_id) {
  std::wstring key = L"Software\\Classes\\AppUserModelId\\";
  key += W(app_id);
  LONG r = RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
  if (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND) return S_OK;
  return HRESULT_FROM_WIN32(r);
}

std::u16string FullPath(const std::u16string& path) {
  std::wstring in(W(path));
  for (wchar_t& c : in) {
    if (c == L'/') c = L'\\';
  }
  DWORD n = GetFullPathNameW(in.c_str(), 0, nullptr, nullptr);
  if (n == 0) return path;
  std::wstring out(n, L'\0');
  n = GetFullPathNameW(in.c_str(), n, out.data(), nullptr);
  out.resize(n);
  return U16(out.c_str(), out.size());
}

std::u16string PickFolder(const std::u16string& title) {
  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  bool need_uninit = (hr == S_OK || hr == S_FALSE);

  IFileOpenDialog* pfd = nullptr;
  hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(&pfd));
  if (FAILED(hr) || !pfd) {
    if (need_uninit) CoUninitialize();
    return std::u16string();
  }

  if (!title.empty()) {
    pfd->SetTitle(W(title));
  }
  FILEOPENDIALOGOPTIONS opt = 0;
  if (SUCCEEDED(pfd->GetOptions(&opt))) {
    pfd->SetOptions(opt | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
  }

  HWND owner = GetForegroundWindow();
  hr = pfd->Show(owner);
  std::u16string result;
  if (SUCCEEDED(hr)) {
    IShellItem* psi = nullptr;
    if (SUCCEEDED(pfd->GetResult(&psi)) && psi) {
      PWSTR path = nullptr;
      if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
        result = U16(path);
        CoTaskMemFree(path);
      }
      psi->Release();
    }
  }
  pfd->Release();
  if (need_uninit) CoUninitialize();
  return result;
}

std::u16string PickFile(const std::u16string& title) {
  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  bool need_uninit = (hr == S_OK || hr == S_FALSE);

  IFileOpenDialog* pfd = nullptr;
  hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(&pfd));
  if (FAILED(hr) || !pfd) {
    if (need_uninit) CoUninitialize();
    return std::u16string();
  }

  if (!title.empty()) {
    pfd->SetTitle(W(title));
  }
  FILEOPENDIALOGOPTIONS opt = 0;
  if (SUCCEEDED(pfd->GetOptions(&opt))) {
    pfd->SetOptions(opt | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
  }

  HWND owner = GetForegroundWindow();
  hr = pfd->Show(owner);
  std::u16string result;
  if (SUCCEEDED(hr)) {
    IShellItem* psi = nullptr;
    if (SUCCEEDED(pfd->GetResult(&psi)) && psi) {
      PWSTR path = nullptr;
      if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
        result = U16(path);
        CoTaskMemFree(path);
      }
      psi->Release();
    }
  }
  pfd->Release();
  if (need_uninit) CoUninitialize();
  return result;
}

}  // namespace devsvc
}  // namespace gesher
