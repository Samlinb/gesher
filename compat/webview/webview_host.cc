// Gesher: the WebView2 host behind android.webkit.WebView (webview_host.h,
// docs/webview.md).

#include "webview_host.h"
#include "owned_stream.h"

#include <shobjidl.h>
#include <bcrypt.h>
#include <urlmon.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <set>
#include <utility>

namespace gesher::webview {

namespace {

void ScheduleControllerAdvance(bool completed);
void DrainControllerAdvance();
bool g_controller_advance_pending = false;
bool g_controller_completed_pending = false;
unsigned g_controller_callback_depth = 0;
bool g_controller_advance_deferred = false;
bool g_controller_completion_deferred = false;
struct ControllerCallbackScope {
  ControllerCallbackScope() { ++g_controller_callback_depth; }
  ~ControllerCallbackScope() {
    if (--g_controller_callback_depth == 0 && g_controller_advance_deferred) {
      const bool completed = g_controller_completion_deferred;
      g_controller_advance_deferred = g_controller_completion_deferred = false;
      ScheduleControllerAdvance(completed);
    }
  }
};

// A CDP/script/resource completion can pump STA messages just like a
// controller callback. Apply the lease to every SDK handler in this host.
template <typename I, typename F>
Com<I> HostCallback(REFIID iid, F&& fn) {
  return Callback<I>(iid, [fn = std::forward<F>(fn)](auto... args) mutable -> HRESULT {
    ControllerCallbackScope callback;
    return fn(args...);
  });
}
#undef GESHER_CALLBACK
#define GESHER_CALLBACK(I, ...) ::gesher::webview::HostCallback<I>(IID_##I, __VA_ARGS__)

constexpr UINT kRunTask = WM_APP + 1;
constexpr UINT kShutdownTask = WM_APP + 2;
constexpr wchar_t kTaskClass[] = L"GesherWebViewTasks";
constexpr wchar_t kContainerClass[] = L"GesherWebView";
constexpr wchar_t kParkingClass[] = L"GesherWebViewParking";
constexpr wchar_t kBridgePrefix[] = L"/.gesher-js-bridge/";
constexpr size_t kBridgeBodyLimit = 1024 * 1024;
constexpr ULONGLONG kBridgeTimeoutMs = 30'000;

bool NavigationTracing() {
  static const bool enabled = [] {
    const char* value = getenv("GESHER_TRACE_WEBVIEW_NAVIGATION");
    return value != nullptr && strcmp(value, "1") == 0;
  }();
  return enabled;
}

// Opt-in event-order diagnostics. IDs and outcomes only, no URLs or document data.
void TraceNavigation(unsigned long long host, const char* format, ...) {
  if (!NavigationTracing()) return;
  char message[512] = {};
  va_list args;
  va_start(args, format);
  vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  fprintf(stderr, "gesher-webview: navigation-trace native host=%llu tick=%llu %s\n", host,
          static_cast<unsigned long long>(GetTickCount64()), message);
  fflush(stderr);
}

// --- The WebView thread ---------------------------------------------------

// Never hold this mutex while dispatching callbacks, releasing COM or waiting.
std::mutex g_lifecycle_mutex;
enum class ThreadPhase { kRunning, kClosing, kJoined };
ThreadPhase g_thread_phase = ThreadPhase::kRunning;
HANDLE g_thread = nullptr;
HANDLE g_ready = nullptr;
DWORD g_thread_id = 0;
HWND g_task_window = nullptr;  // published under g_lifecycle_mutex
HWND g_parking = nullptr;     // owned by the WebView STA
HWINEVENTHOOK g_location_hook = nullptr;
size_t g_public_hosts = 0;
size_t g_global_operations = 0;
bool g_cleanup_started = false;
bool g_cleanup_queued = false;
bool g_shutdown_ok = false;
bool g_thread_ready = false;
bool g_owner_cleanup_ok = false;  // only the WebView STA writes this
ATOM g_task_class = 0, g_container_class = 0, g_parking_class = 0;
bool (*g_thread_exit)() = nullptr;

void TryShutdown();

// The caller retains ownership until after unlocking on every rejection.
bool QueueTaskLocked(std::function<void()>* task) {
  return g_task_window != nullptr &&
      PostMessageW(g_task_window, kRunTask, 0, reinterpret_cast<LPARAM>(task));
}

void WakeShutdown() {
  std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
  if (g_thread_phase == ThreadPhase::kClosing && !g_cleanup_started && !g_cleanup_queued &&
      g_task_window != nullptr && PostMessageW(g_task_window, kShutdownTask, 0, 0)) {
    g_cleanup_queued = true;
  }
}

// This lease survives Destroy until the last environment/controller callback
// releases Impl. Declared before Impl's COM fields, it is destroyed after them.
struct PublicHostLease {
  bool admitted = false;
  ~PublicHostLease() {
    if (!admitted) return;
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    --g_public_hosts;
  }
};

struct GlobalOperation {
  bool admitted = false;
  ~GlobalOperation() {
    if (!admitted) return;
    bool wake = false;
    {
      std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
      --g_global_operations;
      wake = g_thread_phase == ThreadPhase::kClosing && g_global_operations == 0;
    }
    // Defer teardown until the callback's local COM objects and Invoke frame unwind.
    if (wake) WakeShutdown();
  }
};
using GlobalWork = std::shared_ptr<GlobalOperation>;

// Owned and consumed on the STA. A retained SDK handler keeps only empty state
// after completion, so closing does not depend on when the SDK releases it.
struct GlobalCompletion {
  explicit GlobalCompletion(const GlobalWork& work) : operation(work) {}
  GlobalWork operation;
};

void ReportGlobal(int32_t type, int64_t id, int32_t arg, const std::wstring& a);

LRESULT CALLBACK TaskProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == kShutdownTask) {
    {
      std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
      g_cleanup_queued = false;
    }
    TryShutdown();
    return 0;
  }
  if (msg == kRunTask) {
    auto* fn = reinterpret_cast<std::function<void()>*>(lparam);
    (*fn)();
    delete fn;
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK ContainerProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_ERASEBKGND) {
    // The page's background until WebView2 draws (HostOptions.background).
    RECT r;
    GetClientRect(hwnd, &r);
    auto color = static_cast<uint32_t>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    HBRUSH brush = CreateSolidBrush(RGB((color >> 16) & 0xff, (color >> 8) & 0xff, color & 0xff));
    FillRect(reinterpret_cast<HDC>(wparam), &r, brush);
    DeleteObject(brush);
    return 1;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void CALLBACK OnLocationChange(HWINEVENTHOOK, DWORD, HWND hwnd, LONG object, LONG child, DWORD,
                               DWORD);

bool DestroyThreadWindows() {
  bool ok = true;
  if (g_location_hook != nullptr) {
    if (!UnhookWinEvent(g_location_hook)) ok = false;
    g_location_hook = nullptr;
  }
  if (g_parking != nullptr) {
    if (!DestroyWindow(g_parking)) ok = false;
    g_parking = nullptr;
  }
  HWND tasks;
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    tasks = g_task_window;
    g_task_window = nullptr;
  }
  if (tasks != nullptr && !DestroyWindow(tasks)) ok = false;
  HINSTANCE instance = GetModuleHandleW(nullptr);
  if (g_parking_class && !UnregisterClassW(kParkingClass, instance)) ok = false;
  if (g_container_class && !UnregisterClassW(kContainerClass, instance)) ok = false;
  if (g_task_class && !UnregisterClassW(kTaskClass, instance)) ok = false;
  return ok;
}

DWORD WINAPI ThreadMain(void* ready) {
  // Window's class initialization establishes this same process DPI policy.
  // A WebView can precede the Activity's first window: establish it before
  // our parking window and WebView2 snapshot the old default. Changing the
  // process default afterwards makes the next controller fail INVALID_STATE.
  // If a manifest/earlier caller already set it, Windows keeps that policy.
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  HWND tasks = nullptr;
  if (SUCCEEDED(apartment)) {
    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.hInstance = instance;
    wc.lpfnWndProc = TaskProc;
    wc.lpszClassName = kTaskClass;
    g_task_class = RegisterClassExW(&wc);
    wc.lpfnWndProc = ContainerProc;
    wc.lpszClassName = kContainerClass;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
    g_container_class = RegisterClassExW(&wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = kParkingClass;
    g_parking_class = RegisterClassExW(&wc);
    tasks = CreateWindowExW(0, kTaskClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                            instance, nullptr);
    g_parking = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kParkingClass,
                                L"Gesher WebView (parked)", WS_POPUP | WS_CLIPCHILDREN, -32000,
                                -32000, 64, 64, nullptr, nullptr, instance, nullptr);
    g_location_hook = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
        nullptr, OnLocationChange, GetCurrentProcessId(), 0, WINEVENT_OUTOFCONTEXT);
  }
  bool ready_ok = SUCCEEDED(apartment) && tasks != nullptr && g_parking != nullptr;
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    g_task_window = tasks;
    g_thread_ready = ready_ok;
  }
  SetEvent(static_cast<HANDLE>(ready));
  if (ready_ok) {
    // Shutdown may have begun while startup was creating its windows.
    WakeShutdown();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
      // COM can pump posted tasks after our callback returns but before the
      // SDK's dispatch frame unwinds. Only this outer loop starts controllers.
      DrainControllerAdvance();
    }
  }
  bool ok = DestroyThreadWindows() && g_owner_cleanup_ok;
  if (SUCCEEDED(apartment)) CoUninitialize();
  bool (*thread_exit)();
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    thread_exit = g_thread_exit;
  }
  // CoUninitialize may dispatch final COM callbacks; detach JNI after it.
  if (thread_exit != nullptr && !thread_exit()) ok = false;
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    g_shutdown_ok = ok;
    g_thread_ready = false;
  }
  return 0;
}

bool EnsureThread() {
  HANDLE ready = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    if (g_thread_phase != ThreadPhase::kRunning) return false;
    if (g_thread == nullptr) {
      g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (g_ready == nullptr) return false;
      g_thread = CreateThread(nullptr, 0, ThreadMain, g_ready, 0, &g_thread_id);
      if (g_thread == nullptr) {
        CloseHandle(g_ready);
        g_ready = nullptr;
        return false;
      }
    }
    // Each waiter owns its handle. A concurrent terminal join may close the
    // globals, but neither this wait nor the thread's SetEvent loses ownership.
    if (!DuplicateHandle(GetCurrentProcess(), g_ready, GetCurrentProcess(), &ready,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) return false;
  }
  DWORD wait = WaitForSingleObject(ready, INFINITE);
  CloseHandle(ready);
  std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
  return wait == WAIT_OBJECT_0 && g_thread_phase == ThreadPhase::kRunning && g_thread_ready;
}

bool TryPost(std::function<void()> fn) {
  if (!EnsureThread()) return false;
  auto task = std::make_unique<std::function<void()>>(std::move(fn));
  bool accepted = false;
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    accepted = g_thread_phase == ThreadPhase::kRunning && g_thread_ready &&
        QueueTaskLocked(task.get());
    if (accepted) task.release();
  }
  return accepted;
}

bool PostGlobal(std::function<void(const GlobalWork&)> fn) {
  if (!EnsureThread()) return false;
  auto operation = std::make_shared<GlobalOperation>();
  auto task = std::make_unique<std::function<void()>>(
      [operation, fn = std::move(fn)] { fn(operation); });
  bool accepted = false;
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    if (g_thread_phase == ThreadPhase::kRunning && g_thread_ready) {
      operation->admitted = true;
      ++g_global_operations;
      accepted = QueueTaskLocked(task.get());
      if (accepted) task.release();
      else {
        operation->admitted = false;
        --g_global_operations;
      }
    }
  }
  // In particular, rejected tasks/captures are not destroyed under the mutex.
  return accepted;
}

bool StartsWith(const std::wstring& s, const std::wstring& prefix) {
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

// A navigation retains its fragment, but the document's network request omits
// it. Keep every other byte significant, including queries and escaped '#'.
bool SameDocumentUrl(const std::wstring& request, const std::wstring& document) {
  return request.compare(0, request.find(L'#'), document, 0, document.find(L'#')) == 0;
}

std::wstring Hex(HRESULT hr) {
  wchar_t buf[16];
  swprintf(buf, 16, L"0x%08lx", static_cast<unsigned long>(hr));
  return buf;
}

// --- The environment -------------------------------------------------------

std::mutex g_config_mutex;
std::wstring g_user_data;
std::wstring g_browser_args;
std::wstring g_proxy_args;  // SetProxyArguments
bool g_env_started = false;  // under g_config_mutex: WithEnvironment began creating it
bool g_configured = false;

enum class EnvState { kNone, kCreating, kReady, kFailed };
EnvState g_env_state = EnvState::kNone;  // the WebView thread's
Com<ICoreWebView2Environment> g_env;
HRESULT g_env_error = S_OK;
std::vector<std::function<void(ICoreWebView2Environment*, HRESULT)>> g_env_waiting;

// ICoreWebView2EnvironmentOptions, as WebView2EnvironmentOptions.h would
// give with WRL.
class EnvironmentOptions final : public ICoreWebView2EnvironmentOptions,
                                 public ICoreWebView2EnvironmentOptions6 {
 public:
  explicit EnvironmentOptions(std::wstring args) : args_(std::move(args)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    if (out == nullptr) return E_POINTER;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ICoreWebView2EnvironmentOptions)) {
      *out = static_cast<ICoreWebView2EnvironmentOptions*>(this);
      AddRef();
      return S_OK;
    }
    if (IsEqualIID(riid, IID_ICoreWebView2EnvironmentOptions6)) {
      *out = static_cast<ICoreWebView2EnvironmentOptions6*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --refs_;
    if (n == 0) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR* value) override {
    return Copy(args_, value);
  }
  HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR value) override {
    args_ = value != nullptr ? value : L"";
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Language(LPWSTR* value) override { return Copy(language_, value); }
  HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR value) override {
    language_ = value != nullptr ? value : L"";
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR* value) override {
    return Copy(target_, value);
  }
  HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR value) override {
    target_ = value != nullptr ? value : L"";
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_AllowSingleSignOnUsingOSPrimaryAccount(BOOL* allow) override {
    if (allow == nullptr) return E_POINTER;
    *allow = FALSE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_AllowSingleSignOnUsingOSPrimaryAccount(BOOL) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_AreBrowserExtensionsEnabled(BOOL* enabled) override {
    if (enabled == nullptr) return E_POINTER;
    *enabled = TRUE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_AreBrowserExtensionsEnabled(BOOL) override { return S_OK; }

 private:
  ~EnvironmentOptions() = default;
  static HRESULT Copy(const std::wstring& s, LPWSTR* out) {
    if (out == nullptr) return E_POINTER;
    size_t bytes = (s.size() + 1) * sizeof(wchar_t);
    *out = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
    if (*out == nullptr) return E_OUTOFMEMORY;
    memcpy(*out, s.c_str(), bytes);
    return S_OK;
  }
  std::atomic<ULONG> refs_{1};
  std::wstring args_;
  std::wstring language_;
  // The oldest runtime Gesher's host works with: newer interfaces are asked
  // for with QueryInterface and used when the runtime has them.
  std::wstring target_ = L"86.0.616.0";
};

// Calls fn with the environment (or null and the error), creating it first.
// The WebView thread.
void WithEnvironment(std::function<void(ICoreWebView2Environment*, HRESULT)> fn) {
  switch (g_env_state) {
    case EnvState::kReady:
      fn(g_env.get(), S_OK);
      return;
    case EnvState::kFailed:
      fn(nullptr, g_env_error);
      return;
    case EnvState::kCreating:
      g_env_waiting.push_back(std::move(fn));
      return;
    case EnvState::kNone:
      break;
  }
  g_env_waiting.push_back(std::move(fn));
  g_env_state = EnvState::kCreating;
  std::wstring user_data, args;
  {
    std::lock_guard<std::mutex> lock(g_config_mutex);
    user_data = g_user_data;
    args = g_browser_args;
    if (!g_proxy_args.empty()) args = args.empty() ? g_proxy_args : args + L" " + g_proxy_args;
    g_env_started = true;
  }
  // Chromium stops drawing windows it thinks are covered or off the desktop
  // (tests show windows off it); an app's WebView draws whenever it is shown.
  // Android's accessibility bridge consumes Chromium's native UIA provider.
  // Its MSAA proxy omits heading/ARIA metadata on the AppContainer route.
  // Explicitly request the real provider on runtimes where it is opt-in:
  // https://chromium.googlesource.com/chromium/src/+/main/docs/accessibility/browser/uiautomation.md
  std::wstring all = L"--disable-features=CalculateNativeWinOcclusion "
                     L"--disable-backgrounding-occluded-windows "
                     L"--enable-features=UiaProvider";
  // UIA activates the accessibility tree when a real client requests it.
  // Forcing complete mode globally also expands large editable values on old
  // runtimes and can stall a real form submission before it reaches the server.
  if (!args.empty()) all += L" " + args;
  Com<ICoreWebView2EnvironmentOptions> options(new EnvironmentOptions(all), false);
  auto finish = [](HRESULT hr, ICoreWebView2Environment* env) {
    if (SUCCEEDED(hr) && env != nullptr) {
      g_env = Com<ICoreWebView2Environment>(env);
      g_env_state = EnvState::kReady;
    } else {
      g_env_error = FAILED(hr) ? hr : E_FAIL;
      g_env_state = EnvState::kFailed;
    }
    auto waiting = std::move(g_env_waiting);
    g_env_waiting.clear();
    for (auto& w : waiting) w(g_env.get(), g_env_error);
  };
  auto handler = GESHER_CALLBACK(
      ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler,
      [finish](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
        finish(hr, env);
        return S_OK;
      });
  HRESULT hr = CreateEnvironment(nullptr, user_data.empty() ? nullptr : user_data.c_str(),
                                 options.get(), handler.get());
  if (FAILED(hr)) finish(hr, nullptr);
}

}  // namespace

// --- A WebView ---------------------------------------------------------------

struct Host::Impl : std::enable_shared_from_this<Host::Impl> {
  const unsigned long long trace_id = [] {
    static std::atomic<unsigned long long> next{1};
    return NavigationTracing() ? next.fetch_add(1, std::memory_order_relaxed) : 0ULL;
  }();
  std::shared_ptr<PublicHostLease> admission;
  Listener* listener = nullptr;
  HostOptions options;
  HWND container = nullptr;
  std::atomic<HWND> published_container{nullptr};  // Container(), from any thread
  Com<ICoreWebView2Environment> env;
  Com<ICoreWebView2Controller> controller;
  Com<ICoreWebView2> webview;
  bool ready = false;
  bool failed = false;
  bool destroyed = false;
  bool closing = false;
  std::vector<std::function<void(Impl*)>> pending;  // until ready

  Settings settings;
  bool has_settings = false;
  // The last bounds (applied to the controller once it is ready).
  RECT bounds = {0, 0, 0, 0};
  bool visible = false;
  bool has_bounds = false;
  // The container's place (parent client coordinates) and the holes cut out
  // of its window region (SetBounds).
  RECT clip = {0, 0, 0, 0};
  std::vector<Host::Shape> shapes;
  bool has_region = false;

  // An API navigation (Navigate, reload, history) is on its way: its
  // NavigationStarting is not the page's, so the Listener is not asked.
  bool api_navigation = false;
  // The number (Java's ApiNavigations) of the last Navigate handed to WebView2, and
  // for each main-frame navigation started since, the number when it started:
  // its kPageFinished reports that one, so Java ends the loads it handed over
  // before a navigation that was not superseded.
  int64_t api_number = 0;
  std::map<UINT64, int64_t> started_numbers;
  void NavigationStarted(UINT64 nav, int64_t number) {
    // Superseded navigations' completions may not come: keep the newest only.
    if (started_numbers.size() >= 64) started_numbers.erase(started_numbers.begin());
    started_numbers[nav] = number;
  }
  int64_t NavigationEnded(UINT64 nav) {
    auto it = started_numbers.find(nav);
    if (it == started_numbers.end()) return 0;
    int64_t number = it->second;
    started_numbers.erase(it);
    return number;
  }
  std::wstring main_document;  // the URL of the main frame's navigation
  std::set<UINT64> cancelled;  // navigations the Listener took
  bool network_capture = false;
  bool auth_setup_pending = false;
  bool auth_ready = false;
  ULONGLONG auth_setup_deadline = 0;
  std::map<std::wstring, std::wstring> auth_sessions;
  ULONGLONG network_setup_deadline = 0;
  bool host_timer = false;
  std::map<UINT64, bool> network_navigations;
  void NetworkNavigationStarted(UINT64 nav, const std::wstring& url) {
    if (network_navigations.size() >= 64) network_navigations.erase(network_navigations.begin());
    network_navigations[nav] = network_capture &&
        (url.rfind(L"http://", 0) == 0 || url.rfind(L"https://", 0) == 0);
  }
  struct NetworkFinish {
    int http;
    int32_t status;
    std::wstring url;
    int64_t number;
    ULONGLONG deadline;
  };
  uint64_t network_finish_id = 0;
  std::map<uint64_t, NetworkFinish> network_finishes;
  void ReportNetworkFinish(uint64_t id) {
    auto it = network_finishes.find(id);
    if (it == network_finishes.end()) return;
    NetworkFinish finish = std::move(it->second);
    network_finishes.erase(it);
    if (!destroyed && !closing) Report(kPageFinished, finish.http, finish.status,
        finish.url, std::to_wstring(finish.number), network_capture ? L"network-errors" : L"");
  }
  // Basic authentication of the main document: WebView2 ends the navigation
  // (401) while it waits for the answer, and starts it again with the
  // credentials; to the app it is one page load. The 401's completion is held
  // until the app answers (reported if it cancels), and the retry's start is
  // not reported (CompleteBasicAuth).
  std::wstring auth_pending;  // the URL waiting for the app's answer
  std::wstring auth_retry;    // the URL about to be loaded again
  struct Finish {
    bool held = false;
    int http = 0;
    int32_t status = -1;
    std::wstring url;
    int64_t started_number = 0;
  } auth_finish;

  std::wstring document_script_id;
  uint64_t document_script_generation = 0;
  bool document_script_in_flight = false;
  std::deque<std::function<void(Impl*)>> document_script_waiters;
  uint64_t navigation_generation = 0;
  std::wstring bridge_endpoint;
  bool bridge_guarded = false;
  uint64_t bridge_generation = 0;
  struct PreparedCall {
    std::wstring payload;
    uint64_t generation;
    ULONGLONG deadline;
  };
  std::map<std::wstring, PreparedCall> prepared_calls;
  std::set<std::wstring> bridge_acknowledgments;

  struct Request {
    Com<ICoreWebView2WebResourceRequestedEventArgs> args;
    Com<ICoreWebView2Deferral> deferral;
    Com<ICoreWebView2WebResourceRequest> bridge_request;
    bool bridge = false;
    uint64_t generation = 0;
    ULONGLONG deadline = 0;
  };
  std::map<int64_t, Request> requests;
  int64_t next_request = 1;

  struct Dialog {
    Com<ICoreWebView2ScriptDialogOpeningEventArgs> args;
    Com<ICoreWebView2Deferral> deferral;
    COREWEBVIEW2_SCRIPT_DIALOG_KIND kind;
  };
  std::map<int64_t, Dialog> dialogs;
  int64_t next_dialog = 1;

  // Requests WebView2 waits for (a deferral): permissions, new windows,
  // authentication, certificates. args: the event's arguments.
  struct Deferred {
    Com<IUnknown> args;
    Com<ICoreWebView2Deferral> deferral;
  };
  std::map<int64_t, Deferred> deferred;
  int64_t next_deferred = 1;
  int64_t Defer(IUnknown* args, ICoreWebView2Deferral* deferral) {
    int64_t id = next_deferred++;
    deferred.emplace(id, Deferred{Com<IUnknown>(args), Com<ICoreWebView2Deferral>(deferral)});
    return id;
  }
  // Takes the request back (false when it is gone).
  bool Undefer(int64_t id, Deferred* out) {
    auto it = deferred.find(id);
    if (it == deferred.end()) return false;
    *out = std::move(it->second);
    deferred.erase(it);
    return true;
  }

  Com<ICoreWebView2Find> find;

  std::vector<Com<ICoreWebView2DevToolsProtocolEventReceiver>> receivers;
  bool network_observers = false;
  std::set<std::wstring> listened;  // ListenDevTools' events
  // Run once this (service) host is ready or has failed.
  std::vector<std::function<void(ICoreWebView2*)>> service_waiting;

  // Popup handoffs wait for both controller creation and document scripts.
  // Keep their completion here, separately from work queues that may be dropped.
  uint64_t new_window_ticket = 0;
  std::map<uint64_t, std::function<void(ICoreWebView2*)>> pending_new_windows;

  void CancelPendingNewWindows() {
    auto waiting = std::move(pending_new_windows);
    pending_new_windows.clear();
    for (auto& entry : waiting) entry.second(nullptr);
  }

  void Report(int32_t type, int64_t id = 0, int32_t arg = 0, const std::wstring& a = {},
              const std::wstring& b = {}, const std::wstring& c = {},
              const std::vector<uint8_t>* bytes = nullptr) {
    if (listener != nullptr && !destroyed && !closing) listener->OnEvent(type, id, arg, a, b, c, bytes);
  }
};

namespace {

using Impl = Host::Impl;

std::set<Impl*> g_live;  // the WebView thread's: hosts with a controller
// A logically destroyed view waits for JavaScript to consume its denied XHR
// response before physically closing its controller. No Java arguments are in XHR.
std::map<Impl*, std::shared_ptr<Impl>> g_retiring;
bool FinishDestroy(const std::shared_ptr<Impl>& impl);
void ReadyController(const std::shared_ptr<Impl>& impl);
void StartNetworkObserver(const std::shared_ptr<Impl>& impl);
void StartAuthBroker(const std::shared_ptr<Impl>& impl);
void ControllerSetupFinished(Impl* impl);
std::shared_ptr<Impl> g_service;  // a hidden host for cookies and data, when no WebView exists

// This path is reserved on every origin, including absent/stale capabilities.
// No arguments or method names are ever accepted from the URL.
std::wstring BridgePath(const std::wstring& url) {
  size_t start;
  if (_wcsnicmp(url.c_str(), L"https://", 8) == 0) start = 8;
  else if (_wcsnicmp(url.c_str(), L"http://", 7) == 0) start = 7;
  else return {};
  size_t path = url.find_first_of(L"/?#", start);
  if (path == std::wstring::npos || url[path] != L'/') return {};
  size_t end = url.find_first_of(L"?#", path);
  return url.substr(path, end == std::wstring::npos ? end : end - path);
}

bool ScrubBridgeRequest(ICoreWebView2WebResourceRequest* request) {
  if (request == nullptr) return false;
  // Controller teardown can discard a synthetic response and resume its original
  // request. The original must therefore contain neither a network URI nor a body.
  // Attempt every mutation even if another fails; never dispatch a partial scrub.
  bool content = SUCCEEDED(request->put_Content(nullptr));
  bool method = SUCCEEDED(request->put_Method(L"GET"));
  bool uri = SUCCEEDED(request->put_Uri(L"about:blank"));
  Com<ICoreWebView2HttpRequestHeaders> headers;
  bool framing = SUCCEEDED(request->get_Headers(headers.Put())) && headers;
  if (framing) {
    for (const wchar_t* name : {L"Content-Length", L"Content-Type", L"Transfer-Encoding"}) {
      BOOL present = FALSE;
      if (FAILED(headers->Contains(name, &present))) framing = false;
      else if (present && FAILED(headers->RemoveHeader(name))) framing = false;
    }
  }
  return content && method && uri && framing;
}

void CancelBridgeRequests(Impl* impl) {
  ++impl->bridge_generation;
  impl->prepared_calls.clear();
  for (auto it = impl->requests.begin(); it != impl->requests.end();) {
    if (!it->second.bridge) { ++it; continue; }
    // Keep the original request inert even if closing its controller loses the response.
    if (it->second.bridge_request) ScrubBridgeRequest(it->second.bridge_request.get());
    it->second.deferral->Complete();
    it = impl->requests.erase(it);
  }
}

void ExpireAuthInstall(ULONGLONG now);

void CALLBACK BridgeTimeouts(HWND, UINT, UINT_PTR, DWORD) {
  ULONGLONG now = GetTickCount64();
  ExpireAuthInstall(now);
  for (Impl* impl : g_live) {
    if (impl->auth_setup_pending && now >= impl->auth_setup_deadline) {
      impl->auth_setup_pending = false;
      impl->listener->OnNetworkEvent(L"auth-unavailable", L"{\"reason\":\"setup-timeout\"}");
      impl->Report(kAuthExtension, 0, HRESULT_FROM_WIN32(ERROR_TIMEOUT));
      StartNetworkObserver(impl->shared_from_this());
    }
    if (impl->network_setup_deadline && now >= impl->network_setup_deadline) {
      impl->network_setup_deadline = 0;
      impl->listener->OnNetworkEvent(L"clear", L"{}");
      ReadyController(impl->shared_from_this());
    }
    for (auto it = impl->network_finishes.begin(); it != impl->network_finishes.end();) {
      uint64_t id = it->first;
      bool expired = it->second.deadline <= now;
      ++it;
      if (expired) impl->ReportNetworkFinish(id);
    }
    for (auto it = impl->prepared_calls.begin(); it != impl->prepared_calls.end();) {
      if (it->second.deadline <= now) it = impl->prepared_calls.erase(it);
      else ++it;
    }
    for (auto it = impl->requests.begin(); it != impl->requests.end();) {
      if (!it->second.bridge || it->second.deadline > now) { ++it; continue; }
      if (it->second.bridge_request) ScrubBridgeRequest(it->second.bridge_request.get());
      it->second.deferral->Complete();
      it = impl->requests.erase(it);
    }
  }
}

bool BridgeBody(ICoreWebView2WebResourceRequest* request, std::wstring* out) {
  Com<IStream> stream;
  if (FAILED(request->get_Content(stream.Put())) || !stream) return false;
  STATSTG stat = {};
  if (SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME)) && stat.cbSize.QuadPart > kBridgeBodyLimit) return false;
  std::vector<char> bytes;
  char block[16384];
  while (true) {
    ULONG read = 0;
    HRESULT hr = stream->Read(block, sizeof(block), &read);
    if (FAILED(hr) || read > kBridgeBodyLimit - bytes.size()) return false;
    bytes.insert(bytes.end(), block, block + read);
    if (hr == S_FALSE || read == 0) break;
  }
  if (bytes.empty() || std::find(bytes.begin(), bytes.end(), '\0') != bytes.end()) return false;
  int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                                  static_cast<int>(bytes.size()), nullptr, 0);
  if (count <= 0) return false;
  out->resize(count);
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                             static_cast<int>(bytes.size()), out->data(), count) == count;
}
Host::GlobalCallback g_global_callback = nullptr;

class NullListener final : public Listener {
 public:
  void OnEvent(int32_t, int64_t, int32_t, const std::wstring&, const std::wstring&,
               const std::wstring&, const std::vector<uint8_t>*) override {}
  bool OnNavigationStarting(const std::wstring&, bool, bool, int64_t) override { return false; }
  void OnResourceRequest(int64_t, const std::wstring&, const std::wstring&, const std::wstring&,
                         int32_t, bool) override {}
  std::wstring OnBridgeCall(const std::wstring&, const std::wstring&,
                            const std::wstring&) override {
    return L"{\"e\":\"no bridge\"}";
  }
  void OnDestroyed() override {}
};
NullListener g_null_listener;

void ReportGlobal(int32_t type, int64_t id, int32_t arg, const std::wstring& a) {
  if (g_global_callback != nullptr) g_global_callback(type, id, arg, a);
}

void CALLBACK OnLocationChange(HWINEVENTHOOK, DWORD, HWND hwnd, LONG object, LONG child, DWORD,
                               DWORD) {
  if (object != OBJID_WINDOW || child != CHILDID_SELF || hwnd == nullptr) return;
  if (GetAncestor(hwnd, GA_ROOT) != hwnd) return;  // only top-level windows
  for (Impl* impl : g_live) {
    if (impl->controller && impl->container != nullptr &&
        GetAncestor(impl->container, GA_ROOT) == hwnd) {
      impl->controller->NotifyParentWindowPositionChanged();
    }
  }
}

// Paints children last: hwui's frame (gesher::Window's WM_PAINT) must not
// cover the WebView's container.
void EnsureClipChildren(HWND parent) {
  LONG_PTR style = GetWindowLongPtrW(parent, GWL_STYLE);
  if ((style & WS_CLIPCHILDREN) == 0) SetWindowLongPtrW(parent, GWL_STYLE, style | WS_CLIPCHILDREN);
}

void Reparent(Impl* impl, HWND parent) {
  if (impl->container == nullptr) return;
  if (parent != nullptr && !IsWindow(parent)) parent = nullptr;
  HWND target = parent != nullptr ? parent : g_parking;
  if (GetParent(impl->container) == target) return;
  if (parent == nullptr) ShowWindow(impl->container, SW_HIDE);
  SetParent(impl->container, target);
  if (parent != nullptr) EnsureClipChildren(parent);
  if (impl->controller) impl->controller->NotifyParentWindowPositionChanged();
}

void ApplyBounds(Impl* impl) {
  if (!impl->controller || !impl->has_bounds) return;
  if (!impl->visible) {
    impl->controller->put_IsVisible(FALSE);
    return;
  }
  impl->controller->put_Bounds(impl->bounds);
  impl->controller->put_IsVisible(TRUE);
}

// A shape's region, moved by (dx, dy) (parent client to container coordinates).
HRGN ShapeRegion(const Host::Shape& s, int dx, int dy) {
  RECT r = {s.rect.left + dx, s.rect.top + dy, s.rect.right + dx, s.rect.bottom + dy};
  switch (s.kind) {
    case Host::Shape::kHoleRoundRect:
    case Host::Shape::kClipRoundRect:
      // CreateRoundRectRgn's right and bottom are exclusive by one more pixel.
      return CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1, 2 * s.radius,
                                2 * s.radius);
    case Host::Shape::kHoleOval:
    case Host::Shape::kClipOval:
      return CreateEllipticRgn(r.left, r.top, r.right + 1, r.bottom + 1);
    case Host::Shape::kHolePolygon:
    case Host::Shape::kClipPolygon: {
      if (s.points.size() < 3) return CreateRectRgn(r.left, r.top, r.right, r.bottom);
      std::vector<POINT> pts = s.points;
      for (POINT& p : pts) {
        p.x += dx;
        p.y += dy;
      }
      return CreatePolygonRgn(pts.data(), static_cast<int>(pts.size()), WINDING);
    }
    default:
      return CreateRectRgn(r.left, r.top, r.right, r.bottom);
  }
}

// The container's window region: its client area (or the WebView's own
// outline) less the holes (none of either: no region).
void ApplyRegion(Impl* impl) {
  if (impl->container == nullptr) return;
  int w = impl->clip.right - impl->clip.left;
  int h = impl->clip.bottom - impl->clip.top;
  int dx = -impl->clip.left, dy = -impl->clip.top;
  HRGN region = nullptr;
  for (const Host::Shape& s : impl->shapes) {
    if (s.kind < Host::Shape::kClipRoundRect) continue;
    if (region == nullptr) region = CreateRectRgn(0, 0, w, h);
    HRGN keep = ShapeRegion(s, dx, dy);
    CombineRgn(region, region, keep, RGN_AND);
    DeleteObject(keep);
  }
  for (const Host::Shape& s : impl->shapes) {
    if (s.kind >= Host::Shape::kClipRoundRect) continue;
    RECT r = {s.rect.left + dx, s.rect.top + dy, s.rect.right + dx, s.rect.bottom + dy};
    if (r.right <= 0 || r.bottom <= 0 || r.left >= w || r.top >= h) continue;
    if (region == nullptr) region = CreateRectRgn(0, 0, w, h);
    HRGN cut = ShapeRegion(s, dx, dy);
    CombineRgn(region, region, cut, RGN_DIFF);
    DeleteObject(cut);
  }
  if (region == nullptr && !impl->has_region) return;
  // The system owns `region` from here on.
  SetWindowRgn(impl->container, region, TRUE);
  impl->has_region = region != nullptr;
}

void ApplySettings(Impl* impl) {
  Com<ICoreWebView2Settings> s;
  if (!impl->webview || FAILED(impl->webview->get_Settings(s.Put())) || !s) return;
  const Host::Settings& v = impl->settings;
  s->put_IsScriptEnabled(v.javascript ? TRUE : FALSE);
  s->put_IsWebMessageEnabled(TRUE);
  s->put_AreDefaultScriptDialogsEnabled(FALSE);  // the app's dialogs (kDialog)
  s->put_IsStatusBarEnabled(FALSE);
  s->put_AreDevToolsEnabled(v.devtools ? TRUE : FALSE);
  s->put_AreHostObjectsAllowed(TRUE);
  s->put_IsZoomControlEnabled(v.zoom_controls ? TRUE : FALSE);
  s->put_IsBuiltInErrorPageEnabled(TRUE);
  Com<ICoreWebView2Settings2> s2;
  if (!v.user_agent.empty() && s.As(IID_ICoreWebView2Settings2, &s2)) {
    s2->put_UserAgent(v.user_agent.c_str());
  }
  // An Android WebView has no browser keys (F5, Ctrl+F, ...).
  Com<ICoreWebView2Settings3> s3;
  if (s.As(IID_ICoreWebView2Settings3, &s3)) s3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
  Com<ICoreWebView2Settings5> s5;
  if (s.As(IID_ICoreWebView2Settings5, &s5)) s5->put_IsPinchZoomEnabled(v.pinch_zoom ? TRUE : FALSE);
  Com<ICoreWebView2Settings6> s6;
  if (s.As(IID_ICoreWebView2Settings6, &s6)) s6->put_IsSwipeNavigationEnabled(FALSE);
  // WebSettings.setSafeBrowsingEnabled: Microsoft Defender SmartScreen.
  Com<ICoreWebView2Settings8> s8;
  if (s.As(IID_ICoreWebView2Settings8, &s8)) {
    s8->put_IsReputationCheckingRequired(v.reputation_checking ? TRUE : FALSE);
  }
}

// A JSON string literal.
std::wstring JsonString(const std::wstring& s) {
  std::wstring out = L"\"";
  for (wchar_t ch : s) {
    switch (ch) {
      case L'"': out += L"\\\""; break;
      case L'\\': out += L"\\\\"; break;
      case L'\n': out += L"\\n"; break;
      case L'\r': out += L"\\r"; break;
      case L'\t': out += L"\\t"; break;
      default:
        if (ch < 0x20) {
          wchar_t buf[8];
          swprintf(buf, 8, L"\\u%04x", static_cast<unsigned>(ch));
          out += buf;
        } else {
          out += ch;
        }
    }
  }
  return out + L"\"";
}

// WebStorage takes a serialized origin, not an arbitrary navigation URL. Admit
// only HTTP(S) tuple origins here, before any native work is queued. File URLs
// use Gesher's synthetic origin and custom/opaque schemes need their own mapping.
// The CDP storage-key endpoint also checks Chromium's canonical, nonopaque key
// representation, so a Windows/Chromium parser disagreement fails closed.
bool OriginStorageKey(const std::wstring& origin, std::wstring* key) {
  key->clear();
  if (origin.empty()) return false;
  for (wchar_t c : origin) {
    // Serialized web origins use ASCII (IDN hosts use their Punycode spelling).
    // In particular, reject NUL before calling a null-terminated Windows API.
    if (c <= 0x20 || c >= 0x7f) return false;
  }
  size_t authority = origin.find(L"://");
  if (authority == std::wstring::npos) return false;
  authority += 3;
  if (origin.find_first_of(L"\\?#@%\"<>^") != std::wstring::npos) return false;
  size_t slash = origin.find(L'/', authority);
  if (slash != std::wstring::npos && slash != origin.size() - 1) return false;

  Com<IUri> uri;
  constexpr DWORD flags = Uri_CREATE_CANONICALIZE | Uri_CREATE_NO_IE_SETTINGS |
      Uri_CREATE_NO_PRE_PROCESS_HTML_URI;
  if (FAILED(CreateUri(origin.c_str(), flags, 0, uri.Put())) || !uri) return false;
  DWORD scheme = 0, host_type = 0, host_length = 0, port = 0;
  if (uri->GetScheme(&scheme) != S_OK ||
      (scheme != URL_SCHEME_HTTP && scheme != URL_SCHEME_HTTPS) ||
      uri->GetHostType(&host_type) != S_OK || host_type == Uri_HOST_UNKNOWN ||
      uri->GetPropertyLength(Uri_PROPERTY_HOST, &host_length, 0) != S_OK ||
      host_length == 0 || uri->GetPort(&port) != S_OK || port > 65535) return false;
  BSTR absolute = nullptr;
  HRESULT hr = uri->GetPropertyBSTR(Uri_PROPERTY_ABSOLUTE_URI, &absolute,
                                  Uri_PUNYCODE_IDN_HOST);
  if (hr == S_OK && absolute != nullptr) key->assign(absolute, SysStringLen(absolute));
  SysFreeString(absolute);
  if (key->empty() || key->back() != L'/') {
    key->clear();
    return false;
  }
  return true;
}

void Fail(Impl* impl, HRESULT hr, const std::wstring& what) {
  impl->failed = true;
  impl->CancelPendingNewWindows();
  impl->pending.clear();
  impl->document_script_waiters.clear();
  impl->document_script_in_flight = false;
  impl->Report(kFailed, 0, static_cast<int32_t>(hr), what + L": " + Hex(hr));
  auto waiting = std::move(impl->service_waiting);
  impl->service_waiting.clear();
  for (auto& w : waiting) w(nullptr);
  ControllerSetupFinished(impl);
}

// Runs fn on the WebView thread once the host is ready (dropped if it fails
// or is destroyed).
void Do(const std::shared_ptr<Impl>& impl, std::function<void(Impl*)> fn) {
  PostToWebViewThread([impl, fn = std::move(fn)]() mutable {
    if (impl->destroyed || impl->closing || impl->failed) return;
    if (!impl->ready) {
      impl->pending.push_back(std::move(fn));
      return;
    }
    fn(impl.get());
  });
}

void DrainPendingOperations(Impl* impl) {
  auto pending = std::move(impl->pending);
  impl->pending.clear();
  for (auto& fn : pending) {
    if (impl->destroyed || impl->closing || impl->failed) break;
    fn(impl);
  }
}

void DrainDocumentScriptWaiters(Impl* impl) {
  while (!impl->document_script_waiters.empty() && !impl->document_script_in_flight) {
    if (impl->destroyed || impl->closing || impl->failed || !impl->webview) {
      impl->document_script_waiters.clear();
      return;
    }
    auto fn = std::move(impl->document_script_waiters.front());
    impl->document_script_waiters.pop_front();
    fn(impl);
  }
}

void QueueAfterDocumentScript(Impl* impl, std::function<void(Impl*)> fn) {
  if (impl->destroyed || impl->closing || impl->failed || !impl->webview) return;
  if (impl->document_script_in_flight) {
    impl->document_script_waiters.push_back(std::move(fn));
    return;
  }
  fn(impl);
}

void DoAfterDocumentScript(const std::shared_ptr<Impl>& impl, std::function<void(Impl*)> fn) {
  Do(impl, [fn = std::move(fn)](Impl* impl) mutable {
    QueueAfterDocumentScript(impl, std::move(fn));
  });
}

void DoNavigation(const std::shared_ptr<Impl>& impl, std::function<void(Impl*)> fn) {
  PostToWebViewThread([impl, fn = std::move(fn)]() mutable {
    if (impl->destroyed || impl->closing || impl->failed) return;
    if (impl->ready && impl->webview && !impl->document_script_in_flight) {
      // Already on the STA: no cancellation wrapper or extra allocation is
      // needed when this operation can be handed to the renderer immediately.
      fn(impl.get());
      return;
    }
    // Capture on the STA before either queue. Stop can invalidate a navigation
    // even while the controller or its document settings are still being created.
    uint64_t generation = impl->navigation_generation;
    auto after_ready = [generation, fn = std::move(fn)](Impl* impl) mutable {
      QueueAfterDocumentScript(impl, [generation, fn = std::move(fn)](Impl* impl) {
        if (generation != impl->navigation_generation) return;
        fn(impl);
      });
    };
    if (!impl->ready) impl->pending.push_back(std::move(after_ready));
    else after_ready(impl.get());
  });
}

void StopNavigation(Impl* impl) {
  if (impl->destroyed || impl->closing) return;
  if (impl->listener) impl->listener->OnNetworkEvent(L"auth-stop", L"{}");
  ++impl->navigation_generation;
  impl->CancelPendingNewWindows();
  if (impl->webview) impl->webview->Stop();
}

void FailDocumentScript(Impl* impl, HRESULT hr, const std::wstring& operation) {
  if (impl->webview) impl->webview->Stop();
  Fail(impl, hr, operation);
}

void ApplyDocumentScript(Impl* impl, const std::wstring& script) {
  if (impl->destroyed || impl->closing || impl->failed || !impl->webview) return;
  if (!impl->document_script_id.empty()) {
    HRESULT removed = impl->webview->RemoveScriptToExecuteOnDocumentCreated(
        impl->document_script_id.c_str());
    if (FAILED(removed)) {
      FailDocumentScript(impl, removed, L"Remove document settings script");
      return;
    }
    impl->document_script_id.clear();
  }
  uint64_t generation = ++impl->document_script_generation;
  if (script.empty()) return;
  impl->document_script_in_flight = true;
  std::weak_ptr<Impl> weak = impl->weak_from_this();
  HRESULT hr = impl->webview->AddScriptToExecuteOnDocumentCreated(
      script.c_str(),
      GESHER_CALLBACK(
          ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler,
          [weak, generation](HRESULT error, LPCWSTR id) -> HRESULT {
            auto impl = weak.lock();
            if (!impl) return S_OK;
            impl->document_script_in_flight = false;
            if (impl->destroyed || impl->closing || impl->failed || !impl->webview) {
              impl->document_script_waiters.clear();
              return S_OK;
            }
            if (FAILED(error) || id == nullptr || *id == L'\0') {
              FailDocumentScript(impl.get(), FAILED(error) ? error : E_FAIL,
                                 L"Add document settings script");
              return S_OK;
            }
            if (generation != impl->document_script_generation) {
              // Replaced while it was being added.
              HRESULT removed = impl->webview->RemoveScriptToExecuteOnDocumentCreated(id);
              if (FAILED(removed)) {
                FailDocumentScript(impl.get(), removed, L"Remove superseded document settings script");
                return S_OK;
              }
            } else {
              impl->document_script_id = id;
            }
            DrainDocumentScriptWaiters(impl.get());
            return S_OK;
          })
          .get());
  if (FAILED(hr)) {
    FailDocumentScript(impl, hr, L"Add document settings script");
  }
}

std::wstring Headers(ICoreWebView2HttpRequestHeaders* headers) {
  std::wstring out;
  Com<ICoreWebView2HttpHeadersCollectionIterator> it;
  if (headers == nullptr || FAILED(headers->GetIterator(it.Put())) || !it) return out;
  BOOL has = FALSE;
  while (SUCCEEDED(it->get_HasCurrentHeader(&has)) && has) {
    CoString name, value;
    if (SUCCEEDED(it->GetCurrentHeader(name.Put(), value.Put()))) {
      out += name.str() + L": " + value.str() + L"\r\n";
    }
    BOOL next = FALSE;
    if (FAILED(it->MoveNext(&next)) || !next) break;
  }
  return out;
}

// window.<interface>.<method>(...) reaches the Listener through this host
// object: the bridge script (com.gesher.app.webview.JsBridge) calls
// chrome.webview.hostObjects.sync.gesherBridge.callJava(interface, method, argsJson)
// (not "call": the proxy is a function, whose .call is Function.prototype.call).
class Bridge final : public IDispatch {
 public:
  explicit Bridge(std::weak_ptr<Impl> impl, bool callable = false, DISPID method = kCall)
      : impl_(std::move(impl)), callable_(callable), method_(method) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    if (out == nullptr) return E_POINTER;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDispatch)) {
      *out = static_cast<IDispatch*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --refs_;
    if (n == 0) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* count) override {
    if (count == nullptr) return E_POINTER;
    *count = 0;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo** info) override {
    if (info != nullptr) *info = nullptr;
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR* names, UINT count, LCID,
                                          DISPID* ids) override {
    HRESULT hr = S_OK;
    for (UINT i = 0; i < count; ++i) {
      if (names[i] != nullptr && _wcsicmp(names[i], L"callJava") == 0) {
        ids[i] = kCall;
      } else if (names[i] != nullptr && _wcsicmp(names[i], L"canPost") == 0) {
        ids[i] = kCanPost;
      } else if (names[i] != nullptr && _wcsicmp(names[i], L"prepareCall") == 0) {
        ids[i] = kPrepare;
      } else if (names[i] != nullptr && _wcsicmp(names[i], L"finishCall") == 0) {
        ids[i] = kFinish;
      } else {
        ids[i] = DISPID_UNKNOWN;
        hr = DISP_E_UNKNOWNNAME;
      }
    }
    return hr;
  }
  HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID, LCID, WORD flags, DISPPARAMS* params,
                                   VARIANT* result, EXCEPINFO*, UINT*) override {
    ControllerCallbackScope callback;
    UINT argc = params != nullptr ? params->cArgs : 0;
    if (getenv("GESHER_WEBVIEW_DEBUG") != nullptr) {
      fprintf(stderr, "gesher-webview: bridge Invoke(dispid %ld, flags %u, %u args)%s\n",
              static_cast<long>(id), static_cast<unsigned>(flags), argc,
              callable_ ? " on the method" : "");
      // JavaScript arguments may contain credentials; never print their values.
      fflush(stderr);
    }
    // Without type information WebView2's proxy may read "callJava" as a property
    // and then calls what it got: hand out a callable object for it.
    if ((id == kCall || id == kCanPost || id == kPrepare || id == kFinish) && !callable_
        && (flags & DISPATCH_PROPERTYGET) != 0 && argc == 0) {
      if (result != nullptr) {
        VariantInit(result);
        V_VT(result) = VT_DISPATCH;
        V_DISPATCH(result) = new Bridge(impl_, /*callable=*/true, id);
      }
      return S_OK;
    }
    bool call = (flags & DISPATCH_METHOD) != 0 &&
                (id == kCall || id == kCanPost || id == kPrepare || id == kFinish
                 || (callable_ && id == DISPID_VALUE));
    if (!call) return DISP_E_MEMBERNOTFOUND;
    DISPID operation = callable_ && id == DISPID_VALUE ? method_ : id;
    if (operation == kCanPost) {
      if (argc != 0) return DISP_E_BADPARAMCOUNT;
      bool available = false;
      if (auto impl = impl_.lock()) {
        available = impl->ready && !impl->destroyed && !impl->closing && impl->bridge_guarded
                    && !impl->bridge_endpoint.empty();
      }
      if (result != nullptr) {
        VariantInit(result); V_VT(result) = VT_BOOL;
        V_BOOL(result) = available ? VARIANT_TRUE : VARIANT_FALSE;
      }
      return S_OK;
    }
    if (operation == kFinish) {
      if (argc != 1) return DISP_E_BADPARAMCOUNT;
      std::wstring nonce = Arg(params->rgvarg[0]);
      if (auto impl = impl_.lock()) {
        impl->prepared_calls.erase(nonce);
        impl->bridge_acknowledgments.erase(nonce);
        if (impl->closing && impl->bridge_acknowledgments.empty()) {
          // Leave this IDispatch invocation before disposing its controller.
          PostToWebViewThread([impl] { FinishDestroy(impl); });
        }
      }
      if (result != nullptr) { VariantInit(result); V_VT(result) = VT_EMPTY; }
      return S_OK;
    }
    if (operation == kPrepare) {
      if (argc != 3) return DISP_E_BADPARAMCOUNT;
      auto impl = impl_.lock();
      if (!impl || !impl->ready || impl->destroyed || impl->closing || !impl->bridge_guarded
          || impl->bridge_endpoint.empty()) return E_ABORT;
      ULONGLONG now = GetTickCount64();
      for (auto it = impl->prepared_calls.begin(); it != impl->prepared_calls.end();) {
        if (it->second.deadline <= now) it = impl->prepared_calls.erase(it);
        else ++it;
      }
      if (impl->prepared_calls.size() + impl->bridge_acknowledgments.size() >= 16) return E_OUTOFMEMORY;
      std::wstring object = Arg(params->rgvarg[2]), method = Arg(params->rgvarg[1]);
      std::wstring args = Arg(params->rgvarg[0]);
      if (object.size() > kBridgeBodyLimit || method.size() > kBridgeBodyLimit
          || args.size() > kBridgeBodyLimit) return E_INVALIDARG;
      std::wstring payload = L"{\"version\":1,\"object\":" + JsonString(object)
          + L",\"method\":" + JsonString(method) + L",\"args\":" + args + L"}";
      int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, payload.data(),
          static_cast<int>(payload.size()), nullptr, 0, nullptr, nullptr);
      if (bytes <= 0 || static_cast<size_t>(bytes) > kBridgeBodyLimit) return E_INVALIDARG;
      uint8_t random[32];
      if (BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return E_FAIL;
      constexpr wchar_t hex[] = L"0123456789abcdef";
      std::wstring nonce;
      nonce.reserve(64);
      for (uint8_t byte : random) { nonce += hex[byte >> 4]; nonce += hex[byte & 15]; }
      impl->prepared_calls.emplace(nonce, Impl::PreparedCall{
          std::move(payload), impl->bridge_generation, now + kBridgeTimeoutMs});
      if (result != nullptr) {
        VariantInit(result); V_VT(result) = VT_BSTR;
        V_BSTR(result) = SysAllocStringLen(nonce.data(), static_cast<UINT>(nonce.size()));
      }
      return S_OK;
    }
    if (argc != 3) return DISP_E_BADPARAMCOUNT;
    // Arguments come last to first.
    std::wstring object = Arg(params->rgvarg[2]);
    std::wstring method = Arg(params->rgvarg[1]);
    std::wstring args = Arg(params->rgvarg[0]);
    std::wstring answer = L"{\"e\":\"the WebView is gone\"}";
    if (auto impl = impl_.lock()) {
      if (!impl->destroyed && !impl->closing && impl->listener != nullptr) {
        answer = impl->listener->OnBridgeCall(object, method, args);
      }
    }
    if (result != nullptr) {
      VariantInit(result);
      V_VT(result) = VT_BSTR;
      V_BSTR(result) = SysAllocStringLen(answer.data(), static_cast<UINT>(answer.size()));
    }
    return S_OK;
  }

 private:
  static constexpr DISPID kCall = 1;
  static constexpr DISPID kCanPost = 2;
  static constexpr DISPID kPrepare = 3;
  static constexpr DISPID kFinish = 4;
  ~Bridge() = default;
  static std::wstring Arg(VARIANT& v) {
    if (V_VT(&v) == VT_BSTR) {
      return V_BSTR(&v) != nullptr ? std::wstring(V_BSTR(&v), SysStringLen(V_BSTR(&v)))
                                   : std::wstring();
    }
    VARIANT s;
    VariantInit(&s);
    std::wstring out;
    if (SUCCEEDED(VariantChangeType(&s, &v, 0, VT_BSTR)) && V_BSTR(&s) != nullptr) {
      out.assign(V_BSTR(&s), SysStringLen(V_BSTR(&s)));
    }
    VariantClear(&s);
    return out;
  }
  std::atomic<ULONG> refs_{1};
  std::weak_ptr<Impl> impl_;
  bool callable_;  // the object "callJava" reads as
  DISPID method_;
};

// Registers the controller's and the WebView's handlers. The WebView thread.
bool AddHandlers(const std::shared_ptr<Impl>& shared) {
  Impl* impl = shared.get();
  std::weak_ptr<Impl> weak = shared;
  EventRegistrationToken token;
  ICoreWebView2* wv = impl->webview.get();
  // A response is mandatory even if Java, a listener or the capability is gone.
  // Capture it in the handler so weak/destroyed paths cannot fall through.
  Com<IStream> empty(SHCreateMemStream(nullptr, 0), false);
  Com<ICoreWebView2WebResourceResponse> denied;
  if (!empty || !impl->env || FAILED(impl->env->CreateWebResourceResponse(
          empty.get(), 403, L"Forbidden", L"Cache-Control: no-store\r\nContent-Length: 0\r\n",
          denied.Put())) || !denied) return false;
  Com<ICoreWebView2_22> modern;
  impl->bridge_guarded = impl->webview.As(IID_ICoreWebView2_22, &modern)
      && SUCCEEDED(modern->AddWebResourceRequestedFilterWithRequestSourceKinds(
          L"*://*/.gesher-js-bridge/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
          COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL));
  // Shared/service-worker requests may reach multiple controllers in one environment;
  // each only denies them. DOCUMENT includes frames and dedicated workers.
  impl->host_timer = SetTimer(g_task_window, 0x4742, 1000, BridgeTimeouts) != 0;
  if (!impl->host_timer) impl->bridge_guarded = false;

  wv->add_NavigationStarting(
      GESHER_CALLBACK(ICoreWebView2NavigationStartingEventHandler,
                      [weak](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args)
                          -> HRESULT {
                        auto impl = weak.lock();
                        if (!impl || impl->destroyed) return S_OK;
                        if (impl->failed || impl->closing) {
                          args->put_Cancel(TRUE);
                          UINT64 nav = 0;
                          args->get_NavigationId(&nav);
                          impl->cancelled.insert(nav);
                          return S_OK;
                        }
                        // Capture handed work before the client can issue newer API loads.
                        // This navigation may retire only work already handed
                        // over when its start arrived, not that newer work.
                        const int64_t started_number = impl->api_number;
                        CoString uri;
                        args->get_Uri(uri.Put());
                        BOOL user = FALSE, redirect = FALSE;
                        args->get_IsUserInitiated(&user);
                        args->get_IsRedirected(&redirect);
                        bool api = impl->api_navigation && !redirect;
                        if (!redirect) impl->api_navigation = false;
                        std::wstring url = uri.str();
                        if (NavigationTracing()) {
                          UINT64 nav = 0;
                          args->get_NavigationId(&nav);
                          TraceNavigation(impl->trace_id,
                              "event=start nav=%llu handed=%lld api=%d redirect=%d user=%d",
                              static_cast<unsigned long long>(nav),
                              static_cast<long long>(started_number), api,
                              redirect != FALSE, user != FALSE);
                        }
                        if (!impl->auth_retry.empty() && url == impl->auth_retry && !redirect) {
                          impl->auth_retry.clear();
                          impl->main_document = url;
                          UINT64 nav = 0;
                          args->get_NavigationId(&nav);
                          impl->NetworkNavigationStarted(nav, url);
                          impl->NavigationStarted(nav, started_number);
                          return S_OK;
                        }
                        impl->auth_retry.clear();
                        if (!api && impl->listener != nullptr &&
                            impl->listener->OnNavigationStarting(url, user != FALSE,
                                                                 redirect != FALSE,
                                                                 started_number)) {
                          args->put_Cancel(TRUE);
                          // Its NavigationCompleted (OPERATION_CANCELED) is not the
                          // app's: no onPageFinished for a navigation it took.
                          UINT64 nav = 0;
                          args->get_NavigationId(&nav);
                          impl->cancelled.insert(nav);
                          return S_OK;
                        }
                        impl->main_document = url;
                        UINT64 download_nav = 0;
                        args->get_NavigationId(&download_nav);
                        if (!redirect) impl->NetworkNavigationStarted(download_nav, url);
                        if (!redirect) {
                          CancelBridgeRequests(impl.get());
                          UINT64 nav = 0;
                          args->get_NavigationId(&nav);
                          impl->NavigationStarted(nav, started_number);
                          impl->Report(kPageStarted, static_cast<int64_t>(nav), api ? 1 : 0, url,
                                       std::to_wstring(started_number));
                        }
                        return S_OK;
                      })
          .get(),
      &token);

  wv->add_NavigationCompleted(
      GESHER_CALLBACK(ICoreWebView2NavigationCompletedEventHandler,
                      [weak](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args)
                          -> HRESULT {
                        auto impl = weak.lock();
                        if (!impl || impl->destroyed) return S_OK;
                        UINT64 nav = 0;
                        args->get_NavigationId(&nav);
                        if (impl->cancelled.erase(nav) > 0) return S_OK;
                        BOOL ok = FALSE;
                        args->get_IsSuccess(&ok);
                        COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
                        args->get_WebErrorStatus(&status);
                        bool auth_wait =
                            !impl->auth_pending.empty() && !ok &&
                            status == COREWEBVIEW2_WEB_ERROR_STATUS_VALID_AUTHENTICATION_CREDENTIALS_REQUIRED;
                        int http = 0;
                        Com<ICoreWebView2NavigationCompletedEventArgs2> a2;
                        Com<ICoreWebView2NavigationCompletedEventArgs> a(args);
                        if (a.As(IID_ICoreWebView2NavigationCompletedEventArgs2, &a2)) {
                          a2->get_HttpStatusCode(&http);
                        }
                        CoString source;
                        sender->get_Source(source.Put());
                        std::wstring url = source.str();
                        if (url.empty() || url == L"about:blank") url = impl->main_document;
                        int64_t started = impl->NavigationEnded(nav);
                        TraceNavigation(impl->trace_id,
                            "event=finished nav=%llu handed=%lld latest=%lld ok=%d status=%d http=%d",
                            static_cast<unsigned long long>(nav),
                            static_cast<long long>(started),
                            static_cast<long long>(impl->api_number), ok != FALSE,
                            static_cast<int>(status), http);
                        auto network = impl->network_navigations.find(nav);
                        bool network_owned = impl->network_capture && network != impl->network_navigations.end()
                            && network->second && !ok && http < 400 && !auth_wait;
                        if (network != impl->network_navigations.end()) impl->network_navigations.erase(network);
                        if (auth_wait) {
                          impl->auth_finish = {true, http, static_cast<int32_t>(status), url, started};
                          return S_OK;
                        }
                        if (network_owned) {
                          // A read-only protocol round trip lets already queued network events
                          // reach Java before the original COM terminal. No CDP/COM ID mapping.
                          if (impl->network_finishes.size() >= 64) {
                            impl->ReportNetworkFinish(impl->network_finishes.begin()->first);
                          }
                          uint64_t finish = ++impl->network_finish_id;
                          impl->network_finishes.emplace(finish, Impl::NetworkFinish{
                              http, static_cast<int32_t>(status), url, started, GetTickCount64() + 1000});
                          HRESULT barrier = impl->webview->CallDevToolsProtocolMethod(L"Page.getFrameTree", L"{}",
                              GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
                                  [weak, finish](HRESULT, LPCWSTR) -> HRESULT {
                                    if (auto impl = weak.lock()) impl->ReportNetworkFinish(finish);
                                    return S_OK;
                                  }).get());
                          if (FAILED(barrier)) impl->ReportNetworkFinish(finish);
                        } else {
                          impl->Report(kPageFinished, http, ok ? -1 : static_cast<int32_t>(status), url,
                                       std::to_wstring(started));
                        }
                        return S_OK;
                      })
          .get(),
      &token);

  wv->add_ContentLoading(
      GESHER_CALLBACK(ICoreWebView2ContentLoadingEventHandler,
                      [weak](ICoreWebView2*, ICoreWebView2ContentLoadingEventArgs* args) -> HRESULT {
                        auto impl = weak.lock();
                        if (!impl) return S_OK;
                        BOOL error = FALSE;
                        args->get_IsErrorPage(&error);
                        impl->Report(kContentLoading, 0, error ? 1 : 0);
                        return S_OK;
                      })
          .get(),
      &token);

  wv->add_SourceChanged(
      GESHER_CALLBACK(ICoreWebView2SourceChangedEventHandler,
                      [weak](ICoreWebView2* sender, ICoreWebView2SourceChangedEventArgs* args) -> HRESULT {
                        auto impl = weak.lock();
                        if (!impl) return S_OK;
                        CoString source;
                        sender->get_Source(source.Put());
                        BOOL new_document = TRUE; // Fail closed: never invent a fragment finish.
                        args->get_IsNewDocument(&new_document);
                        impl->Report(kSourceChanged, impl->api_number, new_document ? 1 : 0,
                                     source.str());
                        return S_OK;
                      })
          .get(),
      &token);

  wv->add_HistoryChanged(
      GESHER_CALLBACK(ICoreWebView2HistoryChangedEventHandler,
                      [weak](ICoreWebView2* sender, IUnknown*) -> HRESULT {
                        auto impl = weak.lock();
                        if (!impl) return S_OK;
                        BOOL back = FALSE, forward = FALSE;
                        sender->get_CanGoBack(&back);
                        sender->get_CanGoForward(&forward);
                        impl->Report(kHistory, 0, (back ? 1 : 0) | (forward ? 2 : 0));
                        return S_OK;
                      })
          .get(),
      &token);

  wv->add_DocumentTitleChanged(
      GESHER_CALLBACK(ICoreWebView2DocumentTitleChangedEventHandler,
                      [weak](ICoreWebView2* sender, IUnknown*) -> HRESULT {
                        auto impl = weak.lock();
                        if (!impl) return S_OK;
                        CoString title;
                        sender->get_DocumentTitle(title.Put());
                        impl->Report(kTitle, 0, 0, title.str());
                        return S_OK;
                      })
          .get(),
      &token);

  wv->add_ScriptDialogOpening(
      GESHER_CALLBACK(ICoreWebView2ScriptDialogOpeningEventHandler,
                      [weak](ICoreWebView2*, ICoreWebView2ScriptDialogOpeningEventArgs* args)
                          -> HRESULT {
                        auto impl = weak.lock();
                        if (!impl || impl->destroyed) return S_OK;
                        Impl::Dialog d;
                        d.args = Com<ICoreWebView2ScriptDialogOpeningEventArgs>(args);
                        args->GetDeferral(d.deferral.Put());
                        args->get_Kind(&d.kind);
                        CoString uri, message, text;
                        args->get_Uri(uri.Put());
                        args->get_Message(message.Put());
                        args->get_DefaultText(text.Put());
                        int64_t id = impl->next_dialog++;
                        int32_t kind = static_cast<int32_t>(d.kind) + 1;
                        impl->dialogs.emplace(id, std::move(d));
                        impl->Report(kDialog, id, kind, uri.str(), message.str(), text.str());
                        return S_OK;
                      })
          .get(),
      &token);

  // Every request is seen here; the Listener gets file URLs, documents, and
  // with intercept_all (WebViewClient.shouldInterceptRequest) the rest.
  wv->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
  HRESULT request_hook = wv->add_WebResourceRequested(
      GESHER_CALLBACK(ICoreWebView2WebResourceRequestedEventHandler,
                      [weak, denied](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args)
                          -> HRESULT {
                        Com<ICoreWebView2WebResourceRequest> request;
                        CoString uri;
                        if (FAILED(args->get_Request(request.Put())) || !request
                            || FAILED(request->get_Uri(uri.Put())) || uri.str().empty()) {
                          // An unidentified request may contain a bridge body. Do not
                          // let getter failures release it to its original destination.
                          if (request) ScrubBridgeRequest(request.get());
                          if (SUCCEEDED(args->put_Response(denied.get()))) return S_OK;
                          if (auto impl = weak.lock()) {
                            impl->bridge_guarded = false;
                            impl->failed = true;
                            impl->webview->Stop();
                            impl->controller->Close();
                          }
                          return E_ABORT;
                        }
                        std::wstring url = uri.str();
                        std::wstring path = BridgePath(url);
                        if (StartsWith(path, kBridgePrefix)) {
                          // Set denial before deferral, capability, body or Java work.
                          if (FAILED(args->put_Response(denied.get()))) {
                            // Never release an original POST after a failed denial.
                            ScrubBridgeRequest(request.get());
                            if (auto impl = weak.lock()) {
                              impl->bridge_guarded = false;
                              impl->failed = true;
                              impl->webview->Stop();
                              impl->controller->Close();
                            }
                            return E_ABORT;
                          }
                          auto impl = weak.lock();
                          bool eligible = impl && !impl->destroyed && !impl->closing && impl->bridge_guarded
                              && impl->listener != nullptr && !impl->bridge_endpoint.empty()
                              && path == impl->bridge_endpoint && url.find_first_of(L"?#") == std::wstring::npos;
                          Com<ICoreWebView2WebResourceRequestedEventArgs2> source;
                          COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS kind =
                              COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_NONE;
                          if (!Com<ICoreWebView2WebResourceRequestedEventArgs>(args).As(
                                  IID_ICoreWebView2WebResourceRequestedEventArgs2, &source)
                              || FAILED(source->get_RequestedSourceKind(&kind))
                              || kind != COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_DOCUMENT)
                            eligible = false;
                          CoString method;
                          if (FAILED(request->get_Method(method.Put())) || method.str() != L"POST") eligible = false;
                          std::wstring body;
                          if (eligible && !BridgeBody(request.get(), &body)) eligible = false;
                          // HTTP carries only an opaque one-use ticket. Java arguments
                          // came through IDispatch and never enter a browser request.
                          std::wstring payload;
                          if (eligible) {
                            auto prepared = impl->prepared_calls.find(body);
                            if (prepared == impl->prepared_calls.end()
                                || prepared->second.generation != impl->bridge_generation
                                || prepared->second.deadline <= GetTickCount64()) eligible = false;
                            else {
                              payload = std::move(prepared->second.payload);
                              impl->prepared_calls.erase(prepared);
                              impl->bridge_acknowledgments.insert(body);
                            }
                          }
                          // Read the bounded private copy first, then scrub EVERY reserved
                          // request before deferral or any early return from this handler.
                          if (!ScrubBridgeRequest(request.get())) {
                            if (impl) {
                              impl->bridge_guarded = false;
                              impl->failed = true;
                              impl->webview->Stop();
                              impl->controller->Close();
                            }
                            return E_ABORT;
                          }
                          if (!eligible) return S_OK;
                          Impl::Request r;
                          r.args = Com<ICoreWebView2WebResourceRequestedEventArgs>(args);
                          r.bridge_request = request;
                          if (FAILED(args->GetDeferral(r.deferral.Put()))) return S_OK;
                          r.bridge = true; r.generation = impl->bridge_generation;
                          r.deadline = GetTickCount64() + kBridgeTimeoutMs;
                          int64_t id = impl->next_request++;
                          impl->requests.emplace(id, std::move(r));
                          if (!impl->listener->OnBridgeRequest(id, payload)) {
                            auto it = impl->requests.find(id);
                            if (it != impl->requests.end()) {
                              it->second.deferral->Complete(); impl->requests.erase(it);
                            }
                          }
                          return S_OK;
                        }
                        auto impl = weak.lock();
                        if (!impl || impl->destroyed || impl->closing || impl->listener == nullptr) return S_OK;
                        COREWEBVIEW2_WEB_RESOURCE_CONTEXT context =
                            COREWEBVIEW2_WEB_RESOURCE_CONTEXT_OTHER;
                        args->get_ResourceContext(&context);
                        bool file = StartsWith(url, std::wstring(kFileOrigin) + L"/");
                        bool document = context == COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT;
                        if (!file && !document && !impl->settings.intercept_all) return S_OK;
                        CoString method;
                        request->get_Method(method.Put());
                        Com<ICoreWebView2HttpRequestHeaders> headers;
                        request->get_Headers(headers.Put());
                        Impl::Request r;
                        r.args = Com<ICoreWebView2WebResourceRequestedEventArgs>(args);
                        if (FAILED(args->GetDeferral(r.deferral.Put()))) return S_OK;
                        int64_t id = impl->next_request++;
                        impl->requests.emplace(id, std::move(r));
                        bool main = document && SameDocumentUrl(url, impl->main_document);
                        if (document) TraceNavigation(impl->trace_id,
                            "event=request request=%lld handed=%lld context=%d main=%d file=%d",
                            static_cast<long long>(id), static_cast<long long>(impl->api_number),
                            static_cast<int>(context), main, file);
                        impl->listener->OnResourceRequest(id, url, method.str(),
                                                          Headers(headers.get()),
                                                          static_cast<int32_t>(context), main);
                        return S_OK;
                      })
          .get(),
      &token);
  if (FAILED(request_hook)) return false;

  wv->add_NewWindowRequested(
      GESHER_CALLBACK(ICoreWebView2NewWindowRequestedEventHandler,
                      [weak](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args)
                          -> HRESULT {
                        auto impl = weak.lock();
                        if (!impl) return S_OK;
                        // No browser window of WebView2's own: the app decides
                        // (WebChromeClient.onCreateWindow; CompleteNewWindow).
                        args->put_Handled(TRUE);
                        if (impl->destroyed || impl->closing || impl->failed) return S_OK;
                        CoString uri;
                        args->get_Uri(uri.Put());
                        BOOL user = FALSE;
                        args->get_IsUserInitiated(&user);
                        bool dialog = false;
                        Com<ICoreWebView2WindowFeatures> features;
                        if (SUCCEEDED(args->get_WindowFeatures(features.Put())) && features) {
                          BOOL size = FALSE, position = FALSE;
                          features->get_HasSize(&size);
                          features->get_HasPosition(&position);
                          dialog = size || position;
                        }
                        Com<ICoreWebView2Deferral> deferral;
                        if (FAILED(args->GetDeferral(deferral.Put()))) return S_OK;
                        int64_t id = impl->Defer(args, deferral.get());
                        impl->Report(kNewWindow, id, user ? 1 : 0, uri.str(),
                                     dialog ? L"dialog" : L"");
                        return S_OK;
                      })
          .get(),
      &token);

  wv->add_WindowCloseRequested(
      GESHER_CALLBACK(ICoreWebView2WindowCloseRequestedEventHandler,
                      [weak](ICoreWebView2*, IUnknown*) -> HRESULT {
                        if (auto impl = weak.lock()) impl->Report(kCloseWindow);
                        return S_OK;
                      })
          .get(),
      &token);

  // Permissions go to the app (WebChromeClient.onPermissionRequest,
  // onGeolocationPermissionsShowPrompt): CompletePermission.
  wv->add_PermissionRequested(
      GESHER_CALLBACK(ICoreWebView2PermissionRequestedEventHandler,
                      [weak](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args)
                          -> HRESULT {
                        auto impl = weak.lock();
                        Com<ICoreWebView2Deferral> deferral;
                        if (!impl || impl->destroyed || FAILED(args->GetDeferral(deferral.Put()))) {
                          args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
                          return S_OK;
                        }
                        CoString uri;
                        args->get_Uri(uri.Put());
                        COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
                        args->get_PermissionKind(&kind);
                        BOOL user = FALSE;
                        args->get_IsUserInitiated(&user);
                        int64_t id = impl->Defer(args, deferral.get());
                        impl->Report(kPermission, id, static_cast<int32_t>(kind), uri.str(),
                                     user ? L"1" : L"0");
                        return S_OK;
                      })
          .get(),
      &token);

  // chrome.webview.postMessage from the page (WebMessagePort's page side).
  wv->add_WebMessageReceived(
      GESHER_CALLBACK(ICoreWebView2WebMessageReceivedEventHandler,
                      [weak](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args)
                          -> HRESULT {
                        auto impl = weak.lock();
                        if (!impl || impl->destroyed) return S_OK;
                        CoString json, source;
                        args->get_WebMessageAsJson(json.Put());
                        args->get_Source(source.Put());
                        impl->Report(kWebMessage, 0, 0, json.str(), source.str());
                        return S_OK;
                      })
          .get(),
      &token);

  Com<ICoreWebView2_5> wv5;
  if (impl->webview.As(IID_ICoreWebView2_5, &wv5)) {
    wv5->add_ClientCertificateRequested(
        GESHER_CALLBACK(
            ICoreWebView2ClientCertificateRequestedEventHandler,
            [weak](ICoreWebView2*, ICoreWebView2ClientCertificateRequestedEventArgs* args)
                -> HRESULT {
              auto impl = weak.lock();
              Com<ICoreWebView2Deferral> deferral;
              if (!impl || impl->destroyed || FAILED(args->GetDeferral(deferral.Put()))) {
                args->put_Cancel(TRUE);
                return S_OK;
              }
              CoString host;
              args->get_Host(host.Put());
              INT port = 0;
              args->get_Port(&port);
              std::wstring certs = L"[";
              Com<ICoreWebView2ClientCertificateCollection> list;
              UINT32 count = 0;
              if (SUCCEEDED(args->get_MutuallyTrustedCertificates(list.Put())) && list) {
                list->get_Count(&count);
              }
              for (UINT32 i = 0; i < count; ++i) {
                Com<ICoreWebView2ClientCertificate> c;
                CoString subject, issuer, name, pem;
                if (SUCCEEDED(list->GetValueAtIndex(i, c.Put())) && c) {
                  c->get_Subject(subject.Put());
                  c->get_Issuer(issuer.Put());
                  c->get_DisplayName(name.Put());
                  c->ToPemEncoding(pem.Put());
                }
                if (i > 0) certs += L",";
                certs += L"{\"subject\":" + JsonString(subject.str()) +
                         L",\"issuer\":" + JsonString(issuer.str()) +
                         L",\"name\":" + JsonString(name.str()) +
                         L",\"pem\":" + JsonString(pem.str()) + L"}";
              }
              certs += L"]";
              std::wstring cas = L"[";
              Com<ICoreWebView2StringCollection> authorities;
              UINT32 n = 0;
              if (SUCCEEDED(args->get_AllowedCertificateAuthorities(authorities.Put())) &&
                  authorities) {
                authorities->get_Count(&n);
              }
              for (UINT32 i = 0; i < n; ++i) {
                CoString ca;
                authorities->GetValueAtIndex(i, ca.Put());
                if (i > 0) cas += L",";
                cas += JsonString(ca.str());
              }
              cas += L"]";
              int64_t id = impl->Defer(args, deferral.get());
              impl->Report(kClientCert, id, port, host.str(), certs, cas);
              return S_OK;
            })
            .get(),
        &token);
  }

  Com<ICoreWebView2_10> wv10;
  if (impl->webview.As(IID_ICoreWebView2_10, &wv10)) {
    wv10->add_BasicAuthenticationRequested(
        GESHER_CALLBACK(
            ICoreWebView2BasicAuthenticationRequestedEventHandler,
            [weak](ICoreWebView2*, ICoreWebView2BasicAuthenticationRequestedEventArgs* args)
                -> HRESULT {
              auto impl = weak.lock();
              // This late WebView2 callback has already replaced the document.
              // The packaged broker handles consent before that commit. If it
              // cannot handle a challenge, cancel it rather than prompting a
              // second time through a destructive fallback.
              if (!impl || impl->destroyed || impl->closing || impl->listener->UsesAuthBroker()) {
                args->put_Cancel(TRUE);
              } else {
                // Non-Android native embedders own the documented COM callback.
                Com<ICoreWebView2Deferral> deferral;
                if (FAILED(args->GetDeferral(deferral.Put()))) {
                  args->put_Cancel(TRUE);
                  return S_OK;
                }
                CoString uri, challenge;
                args->get_Uri(uri.Put());
                args->get_Challenge(challenge.Put());
                if (uri.str() == impl->main_document) impl->auth_pending = uri.str();
                int64_t id = impl->Defer(args, deferral.get());
                impl->Report(kBasicAuth, id, 0, uri.str(), challenge.str());
                return S_OK;
              }
              if (impl && !impl->destroyed && !impl->closing && impl->listener->UsesAuthBroker()) {
                impl->Report(kFailed, 0, E_NOTIMPL, L"WebView authentication broker unavailable for this challenge");
              }
              return S_OK;
            })
            .get(),
        &token);
  }

  Com<ICoreWebView2_14> wv14;
  if (impl->webview.As(IID_ICoreWebView2_14, &wv14)) {
    wv14->add_ServerCertificateErrorDetected(
        GESHER_CALLBACK(
            ICoreWebView2ServerCertificateErrorDetectedEventHandler,
            [weak](ICoreWebView2*, ICoreWebView2ServerCertificateErrorDetectedEventArgs* args)
                -> HRESULT {
              auto impl = weak.lock();
              Com<ICoreWebView2Deferral> deferral;
              if (!impl || impl->destroyed || FAILED(args->GetDeferral(deferral.Put()))) {
                return S_OK;
              }
              CoString uri, pem;
              args->get_RequestUri(uri.Put());
              COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
              args->get_ErrorStatus(&status);
              Com<ICoreWebView2Certificate> cert;
              if (SUCCEEDED(args->get_ServerCertificate(cert.Put())) && cert) {
                cert->ToPemEncoding(pem.Put());
              }
              int64_t id = impl->Defer(args, deferral.get());
              impl->Report(kServerCertError, id, static_cast<int32_t>(status), uri.str(),
                           pem.str());
              return S_OK;
            })
            .get(),
        &token);
  }

  wv->add_ProcessFailed(
      GESHER_CALLBACK(ICoreWebView2ProcessFailedEventHandler,
                      [weak](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                        auto impl = weak.lock();
                        if (!impl) return S_OK;
                        COREWEBVIEW2_PROCESS_FAILED_KIND kind =
                            COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
                        args->get_ProcessFailedKind(&kind);
                        impl->auth_ready = false;
                        impl->auth_setup_pending = false;
                        impl->listener->OnNetworkEvent(L"auth-unavailable", L"{\"reason\":\"process-failed\"}");
                        impl->network_capture = false;
                        impl->network_navigations.clear();
                        impl->listener->OnNetworkEvent(L"clear", L"{}");
                        impl->Report(kProcessFailed, 0, static_cast<int32_t>(kind));
                        return S_OK;
                      })
          .get(),
      &token);

  Com<ICoreWebView2_2> wv2;
  if (impl->webview.As(IID_ICoreWebView2_2, &wv2)) {
    wv2->add_DOMContentLoaded(
        GESHER_CALLBACK(ICoreWebView2DOMContentLoadedEventHandler,
                        [weak](ICoreWebView2*, ICoreWebView2DOMContentLoadedEventArgs*) -> HRESULT {
                          if (auto impl = weak.lock()) impl->Report(kDomContentLoaded);
                          return S_OK;
                        })
            .get(),
        &token);
  }

  // Downloads go to the app's DownloadListener; WebView2 downloads nothing.
  Com<ICoreWebView2_4> wv4;
  if (impl->webview.As(IID_ICoreWebView2_4, &wv4)) {
    wv4->add_DownloadStarting(
        GESHER_CALLBACK(ICoreWebView2DownloadStartingEventHandler,
                        [weak](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args)
                            -> HRESULT {
                          args->put_Cancel(TRUE);
                          auto impl = weak.lock();
                          if (!impl) return S_OK;
                          Com<ICoreWebView2DownloadOperation> op;
                          if (FAILED(args->get_DownloadOperation(op.Put())) || !op) return S_OK;
                          CoString uri, mime, disposition;
                          op->get_Uri(uri.Put());
                          op->get_MimeType(mime.Put());
                          op->get_ContentDisposition(disposition.Put());
                          INT64 total = -1;
                          op->get_TotalBytesToReceive(&total);
                          impl->Report(kDownload, total, 0, uri.str(), mime.str(), disposition.str());
                          return S_OK;
                        })
            .get(),
        &token);
  }

  ICoreWebView2Controller* c = impl->controller.get();
  c->add_GotFocus(GESHER_CALLBACK(ICoreWebView2FocusChangedEventHandler,
                                  [weak](ICoreWebView2Controller*, IUnknown*) -> HRESULT {
                                    if (auto impl = weak.lock()) impl->Report(kFocus, 0, 1);
                                    return S_OK;
                                  })
                      .get(),
                  &token);
  c->add_LostFocus(GESHER_CALLBACK(ICoreWebView2FocusChangedEventHandler,
                                   [weak](ICoreWebView2Controller*, IUnknown*) -> HRESULT {
                                     if (auto impl = weak.lock()) impl->Report(kFocus, 0, 0);
                                     return S_OK;
                                   })
                       .get(),
                   &token);
  c->add_MoveFocusRequested(
      GESHER_CALLBACK(ICoreWebView2MoveFocusRequestedEventHandler,
                      [weak](ICoreWebView2Controller*, ICoreWebView2MoveFocusRequestedEventArgs* args)
                          -> HRESULT {
                        COREWEBVIEW2_MOVE_FOCUS_REASON reason =
                            COREWEBVIEW2_MOVE_FOCUS_REASON_NEXT;
                        args->get_Reason(&reason);
                        args->put_Handled(TRUE);
                        if (auto impl = weak.lock()) {
                          impl->Report(kFocus, 0,
                                       reason == COREWEBVIEW2_MOVE_FOCUS_REASON_PREVIOUS ? 3 : 2);
                        }
                        return S_OK;
                      })
          .get(),
      &token);

  // The page's console (WebChromeClient.onConsoleMessage) through the
  // DevTools protocol's Runtime domain.
  wv->CallDevToolsProtocolMethod(
      L"Runtime.enable", L"{}",
      GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
                      [](HRESULT, LPCWSTR) -> HRESULT { return S_OK; })
          .get());
  for (const wchar_t* name : {L"Runtime.consoleAPICalled", L"Runtime.exceptionThrown"}) {
    Com<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
    if (FAILED(wv->GetDevToolsProtocolEventReceiver(name, receiver.Put())) || !receiver) continue;
    std::wstring event = name;
    receiver->add_DevToolsProtocolEventReceived(
        GESHER_CALLBACK(ICoreWebView2DevToolsProtocolEventReceivedEventHandler,
                        [weak, event](ICoreWebView2*,
                                      ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args)
                            -> HRESULT {
                          auto impl = weak.lock();
                          if (!impl) return S_OK;
                          CoString json;
                          args->get_ParameterObjectAsJson(json.Put());
                          impl->Report(kConsole, 0, 0, event, json.str());
                          return S_OK;
                        })
            .get(),
        &token);
    impl->receivers.push_back(std::move(receiver));
  }

  impl->network_observers = true;
  for (const wchar_t* name : {L"Page.frameNavigated", L"Network.requestWillBeSent",
          L"Network.responseReceived", L"Network.loadingFinished", L"Network.loadingFailed"}) {
    Com<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
    if (FAILED(wv->GetDevToolsProtocolEventReceiver(name, receiver.Put())) || !receiver) {
      impl->network_observers = false;
      break;
    }
    std::wstring event = name;
    HRESULT added = receiver->add_DevToolsProtocolEventReceived(
        GESHER_CALLBACK(ICoreWebView2DevToolsProtocolEventReceivedEventHandler,
            [weak, event](ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args)
                -> HRESULT {
              auto impl = weak.lock();
              if (!impl || impl->destroyed || impl->closing || !impl->network_capture) return S_OK;
              CoString json;
              int result = FAILED(args->get_ParameterObjectAsJson(json.Put())) ? 0
                  : impl->listener->OnNetworkEvent(event, json.str());
              if (result == 2) {
                // Explicit local identity pressure: stop this view, remain reusable.
                impl->webview->Stop();
              } else if (result != 1) {
                // Retain the original COM error path if the observer becomes unavailable.
                impl->network_capture = false;
                impl->listener->OnNetworkEvent(L"clear", L"{}");
                impl->Report(kFailed, 0, E_FAIL, L"WebView network identity observer unavailable; using navigation errors");
              }
              return S_OK;
            }).get(), &token);
    if (FAILED(added)) { impl->network_observers = false; break; }
    impl->receivers.push_back(std::move(receiver));
  }

  // Authentication is carried only on protocol sessions for the packaged
  // extension worker. Never deliver this binding through page-world messages.
  for (const wchar_t* name : {L"Target.targetCreated", L"Target.targetDestroyed",
          L"Target.targetInfoChanged", L"Target.detachedFromTarget", L"Target.attachedToTarget",
          L"Runtime.bindingCalled", L"Runtime.executionContextCreated",
          L"Runtime.executionContextDestroyed", L"Runtime.executionContextsCleared",
          L"Inspector.targetCrashed"}) {
    Com<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
    if (FAILED(wv->GetDevToolsProtocolEventReceiver(name, receiver.Put())) || !receiver) continue;
    std::wstring event = name;
    HRESULT added = receiver->add_DevToolsProtocolEventReceived(
        GESHER_CALLBACK(ICoreWebView2DevToolsProtocolEventReceivedEventHandler,
            [weak, event](ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args)
                -> HRESULT {
              auto impl = weak.lock();
              if (!impl || impl->destroyed || impl->closing) return S_OK;
              CoString json, session;
              Com<ICoreWebView2DevToolsProtocolEventReceivedEventArgs> original(args);
              Com<ICoreWebView2DevToolsProtocolEventReceivedEventArgs2> modern;
              if (original.As(IID_ICoreWebView2DevToolsProtocolEventReceivedEventArgs2, &modern)) {
                modern->get_SessionId(session.Put());
              }
              if (event.rfind(L"Runtime.", 0) == 0
                  && impl->auth_sessions.count(session.str()) == 0) return S_OK;
              if (FAILED(args->get_ParameterObjectAsJson(json.Put()))) return S_OK;
              impl->Report(kAuthBridge, 0, S_OK, event, json.str(), session.str());
              return S_OK;
            }).get(), &token);
    if (SUCCEEDED(added)) impl->receivers.push_back(std::move(receiver));
  }

  // The JavaScript interfaces' host object.
  VARIANT bridge;
  VariantInit(&bridge);
  V_VT(&bridge) = VT_DISPATCH;
  V_DISPATCH(&bridge) = new Bridge(weak);
  wv->AddHostObjectToScript(L"gesherBridge", &bridge);
  VariantClear(&bridge);
  return true;
}

void ReadyController(const std::shared_ptr<Impl>& impl) {
  if (impl->destroyed || impl->closing || impl->failed || impl->ready) return;
  impl->network_setup_deadline = 0;
  impl->ready = true;
  if (impl->listener != &g_null_listener) g_live.insert(impl.get());
  CoString version;
  if (impl->env) impl->env->get_BrowserVersionString(version.Put());
  impl->Report(kReady, 0, 0, version.str());
  DrainPendingOperations(impl.get());
  auto waiting = std::move(impl->service_waiting);
  impl->service_waiting.clear();
  for (auto& w : waiting) w(impl->webview.get());
  ControllerSetupFinished(impl.get());
}

void StartNetworkObserver(const std::shared_ptr<Impl>& impl) {
  // All subscriptions and frame identity must exist before any queued API load.
  if (!impl->network_observers || !impl->host_timer || impl->listener == &g_null_listener) {
    ReadyController(impl);
    return;
  }
  g_live.insert(impl.get());
  impl->network_setup_deadline = GetTickCount64() + 5000;
  std::weak_ptr<Impl> weak = impl;
  HRESULT page = impl->webview->CallDevToolsProtocolMethod(L"Page.enable", L"{}",
      GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
          [weak](HRESULT hr, LPCWSTR) -> HRESULT {
            auto impl = weak.lock();
            if (!impl || impl->destroyed || impl->closing || impl->failed || impl->ready) return S_OK;
            if (FAILED(hr)) { ReadyController(impl); return S_OK; }
            HRESULT tree = impl->webview->CallDevToolsProtocolMethod(L"Page.getFrameTree", L"{}",
                GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
                    [weak](HRESULT hr, LPCWSTR json) -> HRESULT {
                      auto impl = weak.lock();
                      if (!impl || impl->destroyed || impl->closing || impl->failed || impl->ready) return S_OK;
                      if (FAILED(hr) || json == nullptr
                          || impl->listener->OnNetworkEvent(L"initialize", json) != 1) {
                        ReadyController(impl);
                        return S_OK;
                      }
                      // Zero response-body buffers; a positive 1-byte POST limit (0 is unlimited).
                      HRESULT network = impl->webview->CallDevToolsProtocolMethod(L"Network.enable",
                          L"{\"maxTotalBufferSize\":0,\"maxResourceBufferSize\":0,\"maxPostDataSize\":1}",
                          GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
                              [weak](HRESULT hr, LPCWSTR) -> HRESULT {
                                auto impl = weak.lock();
                                if (!impl || impl->destroyed || impl->closing || impl->failed) return S_OK;
                                if (impl->ready) {
                                  if (SUCCEEDED(hr)) impl->webview->CallDevToolsProtocolMethod(
                                      L"Network.disable", L"{}", nullptr);
                                  return S_OK;
                                }
                                impl->network_capture = SUCCEEDED(hr);
                                ReadyController(impl);
                                return S_OK;
                              }).get());
                      if (FAILED(network)) ReadyController(impl);
                      return S_OK;
                    }).get());
            if (FAILED(tree)) ReadyController(impl);
            return S_OK;
          }).get());
  if (FAILED(page)) ReadyController(impl);
}

constexpr wchar_t kAuthExtensionId[] = L"njmgmkjdhpmipobhjndpkbpegchdmpge";
enum class AuthInstall { kNone, kPending, kReady, kFailed };
AuthInstall g_auth_install = AuthInstall::kNone;
HRESULT g_auth_install_error = S_OK;
ULONGLONG g_auth_install_deadline = 0;
std::vector<std::weak_ptr<Impl>> g_auth_install_waiters;
void NextController();
void ScheduleControllerAdvance(bool completed);


std::wstring AuthExtensionDirectory() {
  std::wstring executable(32768, L'\0');
  DWORD size = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
  if (size == 0 || size >= executable.size()) return {};
  executable.resize(size);
  size_t slash = executable.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return {};
  return executable.substr(0, slash + 1) + L"webview-auth-extension";
}

void AuthInstalled(HRESULT hr, ICoreWebView2BrowserExtension* extension) {
  ControllerCallbackScope callback;
  TraceNavigation(0, "event=auth-installed hr=%ld state=%d callback-depth=%u",
                  static_cast<long>(hr), static_cast<int>(g_auth_install), g_controller_callback_depth);
  if (g_auth_install != AuthInstall::kPending) return;
  BOOL enabled = FALSE;
  CoString id;
  if (SUCCEEDED(hr) && (!extension || FAILED(extension->get_Id(id.Put()))
      || id.str() != kAuthExtensionId || FAILED(extension->get_IsEnabled(&enabled)) || !enabled)) {
    hr = E_ACCESSDENIED;
  }
  if (FAILED(hr) && NavigationTracing()) {
    const auto manifest = AuthExtensionDirectory() + L"\\manifest.json";
    const DWORD attributes = GetFileAttributesW(manifest.c_str());
    const DWORD error = attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
    TraceNavigation(0, "event=auth-extension-install hr=%ld manifest-attributes=%lu manifest-error=%lu",
                    static_cast<long>(hr), static_cast<unsigned long>(attributes), static_cast<unsigned long>(error));
  }
  g_auth_install = SUCCEEDED(hr) ? AuthInstall::kReady : AuthInstall::kFailed;
  g_auth_install_error = hr;
  g_auth_install_deadline = 0;
  auto waiting = std::move(g_auth_install_waiters);
  g_auth_install_waiters.clear();
  for (auto& weak : waiting) {
    auto impl = weak.lock();
    if (impl && !impl->destroyed && !impl->closing && impl->auth_setup_pending) {
      impl->Report(kAuthExtension, 0, hr, SUCCEEDED(hr) ? kAuthExtensionId : L"");
    }
  }
  // Leave the profile mutation's completion callback before starting another
  // controller. Closing admission still drains the already accepted queue.
  ScheduleControllerAdvance(false);
}

void ExpireAuthInstall(ULONGLONG now) {
  if (g_auth_install == AuthInstall::kPending && now >= g_auth_install_deadline)
    AuthInstalled(HRESULT_FROM_WIN32(ERROR_TIMEOUT), nullptr);
}

void StartAuthBroker(const std::shared_ptr<Impl>& impl) {
  if (!impl->listener->UsesAuthBroker()) { StartNetworkObserver(impl); return; }
  impl->auth_setup_pending = true;
  impl->auth_setup_deadline = GetTickCount64() + 15000;
  g_live.insert(impl.get());
  if (!impl->host_timer) {
    impl->auth_setup_pending = false;
    impl->Report(kAuthExtension, 0, E_FAIL);
    StartNetworkObserver(impl);
    return;
  }
  if (g_auth_install == AuthInstall::kReady || g_auth_install == AuthInstall::kFailed) {
    impl->Report(kAuthExtension, 0, g_auth_install_error,
                 g_auth_install == AuthInstall::kReady ? kAuthExtensionId : L"");
    return;
  }
  g_auth_install_waiters.erase(std::remove_if(g_auth_install_waiters.begin(),
      g_auth_install_waiters.end(), [](const auto& weak) {
        auto host = weak.lock();
        return !host || host->destroyed || host->closing || !host->auth_setup_pending;
      }), g_auth_install_waiters.end());
  g_auth_install_waiters.emplace_back(impl);
  if (g_auth_install == AuthInstall::kPending) return;
  g_auth_install = AuthInstall::kPending;
  g_auth_install_deadline = impl->auth_setup_deadline;
  Com<ICoreWebView2_13> modern;
  Com<ICoreWebView2Profile> profile;
  Com<ICoreWebView2Profile7> extensions;
  if (!impl->webview.As(IID_ICoreWebView2_13, &modern)
      || FAILED(modern->get_Profile(profile.Put())) || !profile
      || !profile.As(IID_ICoreWebView2Profile7, &extensions)) {
    AuthInstalled(E_NOINTERFACE, nullptr);
    return;
  }
  auto directory = AuthExtensionDirectory();
  if (directory.empty()) { AuthInstalled(HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND), nullptr); return; }
  // An unpacked extension's public ID is not proof of its source path. Install
  // from the executable's trusted runtime directory once per native process,
  // replacing an earlier same-ID registration rather than adopting its code.
  HRESULT status = extensions->AddBrowserExtension(directory.c_str(),
      GESHER_CALLBACK(ICoreWebView2ProfileAddBrowserExtensionCompletedHandler,
          [](HRESULT hr, ICoreWebView2BrowserExtension* extension) -> HRESULT {
            AuthInstalled(hr, extension);
            return S_OK;
          }).get());
  if (FAILED(status)) AuthInstalled(status, nullptr);
}

void OnController(const std::shared_ptr<Impl>& impl, HRESULT hr,
                  ICoreWebView2Controller* controller) {
  TraceNavigation(impl->trace_id, "event=controller-callback hr=%ld controller=%d destroyed=%d thread=%lu",
                  static_cast<long>(hr), controller != nullptr, impl->destroyed,
                  static_cast<unsigned long>(GetCurrentThreadId()));
  if (impl->destroyed) {
    if (controller != nullptr) controller->Close();
    return;
  }
  if (FAILED(hr) || controller == nullptr) {
    if (NavigationTracing()) {
      DWORD window_process = 0;
      const DWORD window_thread = GetWindowThreadProcessId(impl->container, &window_process);
      TraceNavigation(impl->trace_id,
          "event=controller-failure container-valid=%d window-thread=%lu window-own-process=%d auth-install=%d",
          IsWindow(impl->container), static_cast<unsigned long>(window_thread),
          window_process == GetCurrentProcessId(), static_cast<int>(g_auth_install));
      // The same factory environment is already logged at creation. Observe
      // the real existing browser, rather than infer a profile-option mismatch
      // or browser death from ERROR_INVALID_STATE alone. No paths or URLs.
      unsigned observed = 0;
      for (auto* live : g_live) {
        if (!live->webview) continue;
        if (observed++ == 8) break;
        UINT32 browser = 0;
        const HRESULT queried = live->webview->get_BrowserProcessId(&browser);
        DWORD exit = 0, status = ERROR_SUCCESS;
        HANDLE process = browser ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, browser) : nullptr;
        if (!process) status = browser ? GetLastError() : ERROR_NOT_FOUND;
        else {
          if (!GetExitCodeProcess(process, &exit)) status = GetLastError();
          CloseHandle(process);
        }
        TraceNavigation(impl->trace_id,
            "event=controller-browser-state existing-host=%llu browser-pid=%lu query-hr=%ld process-status=%lu exit=%lu ready=%d",
            static_cast<unsigned long long>(live->trace_id), static_cast<unsigned long>(browser),
            static_cast<long>(queried), static_cast<unsigned long>(status),
            static_cast<unsigned long>(exit), live->ready);
      }
    }
    Fail(impl.get(), FAILED(hr) ? hr : E_FAIL, L"CreateCoreWebView2Controller");
    return;
  }
  impl->controller = Com<ICoreWebView2Controller>(controller);
  if (FAILED(controller->get_CoreWebView2(impl->webview.Put())) || !impl->webview) {
    Fail(impl.get(), E_FAIL, L"get_CoreWebView2");
    return;
  }
  // CSS pixels follow Android's density, not the monitor's scale.
  Com<ICoreWebView2Controller3> c3;
  if (impl->controller.As(IID_ICoreWebView2Controller3, &c3)) {
    c3->put_ShouldDetectMonitorScaleChanges(FALSE);
    c3->put_RasterizationScale(impl->options.scale);
  }
  Com<ICoreWebView2Controller2> c2;
  if (impl->controller.As(IID_ICoreWebView2Controller2, &c2)) {
    uint32_t c = impl->options.background;
    COREWEBVIEW2_COLOR color = {static_cast<BYTE>(c >> 24), static_cast<BYTE>(c >> 16),
                                static_cast<BYTE>(c >> 8), static_cast<BYTE>(c)};
    c2->put_DefaultBackgroundColor(color);
  }
  if (!AddHandlers(impl)) {
    controller->Close();
    Fail(impl.get(), E_FAIL, L"Install internal request guard");
    return;
  }
  if (impl->has_settings) ApplySettings(impl.get());
  ApplyBounds(impl.get());
  StartAuthBroker(impl);
}

// Controller creations waiting for the one in progress (the WebView thread).
std::deque<std::shared_ptr<Impl>> g_controller_queue;
bool g_controller_busy = false;
std::weak_ptr<Impl> g_controller_initializing;
void ControllerSetupFinished(Impl* impl) {
  auto active = g_controller_initializing.lock();
  if (active && active.get() == impl) {
    g_controller_initializing.reset();
    ScheduleControllerAdvance(false);
  }
}
void ControllerDone();

void AdvanceController() {
  // Runtime 131 returned ERROR_INVALID_STATE for a second controller while
  // the first controller's asynchronous extension install mutated this profile.
  // This is the existing setup deadline, with no controller retry or fallback.
  if (g_controller_queue.empty()) return;
  if (g_controller_callback_depth) { ScheduleControllerAdvance(false); return; }
  if (g_controller_busy || g_auth_install == AuthInstall::kPending) return;
  // Extension registration can finish before its worker and DevTools setup.
  // Serialize the complete admitted startup, through Ready/failure/cancel,
  // rather than opening another controller during profile initialization.
  if (!g_controller_initializing.expired()) return;
  auto impl = std::move(g_controller_queue.front());
  g_controller_queue.pop_front();
  g_controller_initializing = impl;
  g_controller_busy = true;
  if (impl->destroyed || !impl->env) {
    ControllerSetupFinished(impl.get());
    ControllerDone();
    return;
  }
  if (NavigationTracing()) {
    const DWORD saved_error = GetLastError();
    HANDLE thread_token = nullptr;
    const DWORD token_status = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &thread_token)
        ? ERROR_SUCCESS : GetLastError();
    if (thread_token) CloseHandle(thread_token);
    TraceNavigation(impl->trace_id,
        "event=controller-create queued=%llu thread=%lu callback-depth=%u same-environment=%d thread-token-status=%lu",
        static_cast<unsigned long long>(g_controller_queue.size()),
        static_cast<unsigned long>(GetCurrentThreadId()), g_controller_callback_depth,
        impl->env.get() == g_env.get(), static_cast<unsigned long>(token_status));
    SetLastError(saved_error);
  }
  ControllerCallbackScope creation;
  HRESULT created = impl->env->CreateCoreWebView2Controller(
      impl->container,
      GESHER_CALLBACK(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,
                      [impl](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
                        ControllerCallbackScope callback;
                        OnController(impl, result, controller);
                        ControllerDone();
                        return S_OK;
                      })
          .get());
  TraceNavigation(impl->trace_id, "event=controller-return hr=%ld", static_cast<long>(created));
  if (FAILED(created)) {
    Fail(impl.get(), created, L"CreateCoreWebView2Controller");
    ControllerDone();
  }
}

void ScheduleControllerAdvance(bool completed) {
  // Posting alone is insufficient: an outgoing COM call in OnController can
  // pump the STA and dispatch that message before the SDK callback unwinds.
  if (g_controller_callback_depth) {
    g_controller_advance_deferred = true;
    g_controller_completion_deferred |= completed;
    return;
  }
  // A synchronous COM call during setup can deliver the extension completion
  // before the controller completion has returned. Keep its busy lease until
  // this continuation runs, rather than creating another controller in that
  // callback. Do not recursively enter the next creation from the completing
  // call: CI observed ERROR_INVALID_STATE in that second creation.
  auto task = std::make_unique<std::function<void()>>([completed] {
    // A nested COM pump may dispatch this message even after callback depth
    // returned to zero. Mark work only; ThreadMain drains after outer dispatch.
    g_controller_advance_pending = true;
    g_controller_completed_pending |= completed;
  });
  DWORD error = ERROR_NOT_READY;
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    // This is completion of admitted work on the owner STA, not new public
    // admission. Closing must still drain its accepted controller requests.
    if (g_thread_ready && !g_cleanup_started) {
      if (QueueTaskLocked(task.get())) {
        task.release();
        return;
      }
      error = GetLastError();
    }
  }
  // Never fall back to creation inside the SDK callback if dispatch fails.
  if (completed) g_controller_busy = false;
  auto waiting = std::move(g_controller_queue);
  g_controller_queue.clear();
  for (auto& impl : waiting)
    Fail(impl.get(), HRESULT_FROM_WIN32(error ? error : ERROR_NOT_READY),
         L"Queue WebView controller continuation");
  WakeShutdown();
}

void ControllerDone() {
  ScheduleControllerAdvance(true);
}

void NextController() { ScheduleControllerAdvance(false); }

void DrainControllerAdvance() {
  if (!g_controller_advance_pending) return;
  const bool completed = g_controller_completed_pending;
  g_controller_advance_pending = g_controller_completed_pending = false;
  if (completed) g_controller_busy = false;
  AdvanceController();
  WakeShutdown();
}

// The WebView thread.
void Start(const std::shared_ptr<Impl>& impl) {
  HWND parent = impl->options.parent;
  if (parent != nullptr && !IsWindow(parent)) parent = nullptr;
  impl->container = CreateWindowExW(
      WS_EX_NOPARENTNOTIFY, kContainerClass, L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0,
      0, 1, 1, parent != nullptr ? parent : g_parking, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (impl->container == nullptr) {
    Fail(impl.get(), HRESULT_FROM_WIN32(GetLastError()), L"CreateWindowEx");
    return;
  }
  impl->published_container.store(impl->container);
  SetWindowLongPtrW(impl->container, GWLP_USERDATA, static_cast<LONG_PTR>(impl->options.background));
  if (parent != nullptr) EnsureClipChildren(parent);
  WithEnvironment([impl](ICoreWebView2Environment* env, HRESULT hr) {
    if (impl->destroyed) return;
    if (env == nullptr) {
      Fail(impl.get(), hr, L"CreateCoreWebView2EnvironmentWithOptions");
      return;
    }
    impl->env = Com<ICoreWebView2Environment>(env);
    // One controller at a time: a second CreateCoreWebView2Controller while
    // one is pending fails with ERROR_INVALID_STATE (0x8007139f; ci run
    // 40129082164, an Activity with two WebViews).
    g_controller_queue.push_back(impl);
    NextController();
  });
}

// Calls fn with a CoreWebView2 of the process (a WebView's, or the hidden
// service host's), or null when WebView2 is unavailable. The WebView thread.
void WithCoreWebView(std::function<void(ICoreWebView2*)> fn) {
  for (Impl* impl : g_live) {
    if (impl->ready && impl->webview) {
      fn(impl->webview.get());
      return;
    }
  }
  if (!g_service) {
    g_service = std::make_shared<Impl>();
    g_service->listener = &g_null_listener;
    g_service->service_waiting.push_back(std::move(fn));
    Start(g_service);
    return;
  }
  if (g_service->ready) {
    fn(g_service->webview.get());
  } else if (g_service->failed) {
    fn(nullptr);
  } else {
    g_service->service_waiting.push_back(std::move(fn));
  }
}

void WithCookieManager(int64_t callback_id,
                       std::function<void(ICoreWebView2CookieManager*)> fn) {
  WithCoreWebView([callback_id, fn = std::move(fn)](ICoreWebView2* wv) {
    Com<ICoreWebView2> holder(wv);
    Com<ICoreWebView2_2> wv2;
    Com<ICoreWebView2CookieManager> cookies;
    if (wv == nullptr || !holder.As(IID_ICoreWebView2_2, &wv2) ||
        FAILED(wv2->get_CookieManager(cookies.Put())) || !cookies) {
      ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(E_NOINTERFACE), L"");
      return;
    }
    fn(cookies.get());
  });
}

}  // namespace

// --- Host ------------------------------------------------------------------

void PostToWebViewThread(std::function<void()> fn) {
  TryPost(std::move(fn));
}

void Host::Configure(const std::wstring& user_data_folder, const std::wstring& browser_args) {
  std::lock_guard<std::mutex> lock(g_config_mutex);
  if (g_configured) return;
  g_configured = true;
  // Java's same-drive paths are drive-less (ADR 0010); ADR 0045 spells
  // another drive /mnt/<drive>/.... WebView2 needs the actual Windows path.
  std::wstring path = user_data_folder;
  if (path.size() >= 6 && path.compare(0, 5, L"/mnt/") == 0 &&
      ((path[5] >= L'a' && path[5] <= L'z') || (path[5] >= L'A' && path[5] <= L'Z')) &&
      (path.size() == 6 || path[6] == L'/')) {
    const wchar_t drive = path[5];
    path = std::wstring(1, drive) + L":\\" + (path.size() > 7 ? path.substr(7) : L"");
  }
  for (wchar_t& ch : path) {
    if (ch == L'/') ch = L'\\';
  }
  if (!path.empty()) {
    wchar_t full[32768];
    DWORD n = GetFullPathNameW(path.c_str(), static_cast<DWORD>(std::size(full)), full, nullptr);
    if (n > 0 && n < std::size(full)) path.assign(full, n);
  }
  g_user_data = path;
  g_browser_args = browser_args;
}

HWND Host::Container() const { return impl_->published_container.load(); }

bool Host::SetProxyArguments(const std::wstring& args) {
  std::lock_guard<std::mutex> lock(g_config_mutex);
  g_proxy_args = args;
  return !g_env_started;
}

std::wstring Host::RuntimeVersion(HRESULT* hr) {
  LPWSTR version = nullptr;
  HRESULT result = AvailableBrowserVersion(&version);
  if (hr != nullptr) *hr = result;
  std::wstring out;
  if (SUCCEEDED(result) && version != nullptr) out = version;
  CoTaskMemFree(version);
  return out;
}

Host* Host::Create(Listener* listener, const HostOptions& options) {
  if (!EnsureThread()) return nullptr;
  auto impl = std::make_shared<Impl>();
  impl->admission = std::make_shared<PublicHostLease>();
  impl->listener = listener;
  impl->options = options;
  std::unique_ptr<Host> host(new Host(impl));
  auto task = std::make_unique<std::function<void()>>([impl] { Start(impl); });
  bool accepted = false;
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    if (g_thread_phase == ThreadPhase::kRunning && g_thread_ready) {
      impl->admission->admitted = true;
      ++g_public_hosts;
      accepted = QueueTaskLocked(task.get());
      if (accepted) task.release();
      else {
        impl->admission->admitted = false;
        --g_public_hosts;
      }
    }
  }
  return accepted ? host.release() : nullptr;
}

namespace {

bool FinishDestroy(const std::shared_ptr<Impl>& impl) {
    if (impl->destroyed) return true;
    if (!impl->bridge_acknowledgments.empty()) return false;
    bool ok = true;
    impl->destroyed = true;
    impl->network_capture = false;
    impl->network_navigations.clear();
    impl->network_finishes.clear();
    impl->listener->OnNetworkEvent(L"clear", L"{}");
    impl->CancelPendingNewWindows();
    // Bridge deferrals have been denied while the controller was still alive;
    // JavaScript consumed their responses and acknowledged them before this close.
    for (auto& r : impl->requests) r.second.deferral->Complete();
    impl->requests.clear();
    for (auto& d : impl->dialogs) d.second.deferral->Complete();
    impl->dialogs.clear();
    for (auto& d : impl->deferred) {
      Com<ICoreWebView2PermissionRequestedEventArgs> permission;
      Com<ICoreWebView2BasicAuthenticationRequestedEventArgs> auth;
      Com<ICoreWebView2ClientCertificateRequestedEventArgs> cert;
      if (d.second.args.As(IID_ICoreWebView2PermissionRequestedEventArgs, &permission)) {
        permission->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
      } else if (d.second.args.As(IID_ICoreWebView2BasicAuthenticationRequestedEventArgs, &auth)) {
        auth->put_Cancel(TRUE);
      } else if (d.second.args.As(IID_ICoreWebView2ClientCertificateRequestedEventArgs, &cert)) {
        cert->put_Cancel(TRUE);
      }
      d.second.deferral->Complete();
    }
    impl->deferred.clear();
    impl->find.Reset();
    g_live.erase(impl.get());
    if (impl->controller && FAILED(impl->controller->Close())) ok = false;
    impl->receivers.clear();
    impl->controller.Reset();
    impl->webview.Reset();
    impl->env.Reset();
    impl->published_container.store(nullptr);
    if (impl->container != nullptr && !DestroyWindow(impl->container)) ok = false;
    impl->container = nullptr;
    impl->pending.clear();
    impl->document_script_waiters.clear();
    impl->document_script_in_flight = false;
    Listener* listener = impl->listener;
    impl->listener = nullptr;
    if (listener != nullptr) listener->OnDestroyed();
    g_retiring.erase(impl.get());
    return ok;
}

void TryShutdown() {
  // Only the owner STA inspects these registries. Pending public creations also
  // retain their admission lease until the last callback has released Impl.
  if (g_controller_busy || !g_controller_queue.empty() || g_env_state == EnvState::kCreating ||
      !g_env_waiting.empty() || !g_live.empty() || !g_retiring.empty()) return;
  if (g_service && !g_service->bridge_acknowledgments.empty()) return;
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    if (g_thread_phase != ThreadPhase::kClosing || g_cleanup_started ||
        g_global_operations != 0 || g_public_hosts != 0) return;
    g_cleanup_started = true;
  }
  bool ok = true;
  if (g_service) {
    g_service->closing = true;
    g_service->bridge_guarded = false;
    CancelBridgeRequests(g_service.get());
    ok = FinishDestroy(g_service);
    g_service.reset();
  }
  g_env.Reset();
  g_global_callback = nullptr;
  g_owner_cleanup_ok = ok;
  PostQuitMessage(0);
}

}  // namespace

int Host::ShutdownIdle(uint32_t timeout_ms, bool (*thread_exit)()) {
  if (timeout_ms == 0 || timeout_ms == INFINITE) return 0;
  ULONGLONG started = GetTickCount64();
  HANDLE thread = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    if (g_thread != nullptr && GetCurrentThreadId() == g_thread_id &&
        WaitForSingleObject(g_thread, 0) == WAIT_TIMEOUT) return 0;
    if (g_thread_phase == ThreadPhase::kJoined) return g_shutdown_ok ? 1 : 3;
    if (g_thread_phase == ThreadPhase::kRunning && g_public_hosts != 0) return 0;
    if (g_thread == nullptr) {
      g_thread_phase = ThreadPhase::kJoined;
      g_shutdown_ok = true;
      return 1;
    }
    if (!DuplicateHandle(GetCurrentProcess(), g_thread, GetCurrentProcess(), &thread,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) {
      return g_thread_phase == ThreadPhase::kRunning ? 0 : 2;
    }
    if (g_thread_phase == ThreadPhase::kRunning) {
      g_thread_phase = ThreadPhase::kClosing;
      g_thread_exit = thread_exit;
    }
  }
  WakeShutdown();
  ULONGLONG elapsed = GetTickCount64() - started;
  DWORD remaining = elapsed >= timeout_ms ? 0 : timeout_ms - static_cast<DWORD>(elapsed);
  DWORD wait = WaitForSingleObject(thread, remaining);
  CloseHandle(thread);
  if (wait != WAIT_OBJECT_0) return 2;
  std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
  if (g_thread_phase != ThreadPhase::kJoined) {
    // Waiters own duplicates; startup waiters own duplicate ready events.
    CloseHandle(g_thread);
    CloseHandle(g_ready);
    g_thread = nullptr;
    g_ready = nullptr;
    g_thread_id = 0;
    g_thread_phase = ThreadPhase::kJoined;
  }
  return g_shutdown_ok ? 1 : 3;
}

void Host::Destroy() {
  std::shared_ptr<Impl> impl = std::move(impl_);
  PostToWebViewThread([impl] {
    if (impl->destroyed || impl->closing) return;
    if (impl->listener) impl->listener->OnNetworkEvent(L"auth-destroy", L"{}");
    impl->auth_ready = false;
    impl->auth_setup_pending = false;
    Com<ICoreWebView2_11> auth_transport;
    if (impl->webview && impl->webview.As(IID_ICoreWebView2_11, &auth_transport)) {
      for (const auto& session : impl->auth_sessions) {
        const std::wstring params = L"{\"sessionId\":" + JsonString(session.first) + L"}";
        impl->webview->CallDevToolsProtocolMethod(L"Target.detachFromTarget", params.c_str(), nullptr);
      }
    }
    impl->auth_sessions.clear();
    impl->closing = true;
    impl->CancelPendingNewWindows();
    impl->bridge_guarded = false;
    // Detach before the Android parent window is destroyed; retain a hidden
    // controller until its synchronous XHR has actually consumed our denial.
    if (impl->container != nullptr) {
      Reparent(impl.get(), g_parking);
      ShowWindow(impl->container, SW_HIDE);
    }
    g_retiring.emplace(impl.get(), impl);
    if (impl->webview) impl->webview->Stop();
    CancelBridgeRequests(impl.get());
    impl->pending.clear();
    impl->document_script_waiters.clear();
    impl->document_script_in_flight = false;
    if (impl->bridge_acknowledgments.empty()) FinishDestroy(impl);
    ControllerSetupFinished(impl.get());
    // No timer forces a controller closed with outstanding acknowledgments.
    // A vanished renderer may retain this inert controller until process exit;
    // even abrupt failure can expose only an opaque ticket, never call arguments.
  });
  delete this;
}

void Host::Navigate(const std::wstring& url, const std::wstring& headers,
                    const std::wstring& method, std::vector<uint8_t> body, int64_t number) {
  SharedBody bytes;
  if (!body.empty() && !method.empty() && method != L"GET") {
    bytes = std::make_shared<const std::vector<uint8_t>>(std::move(body));
  }
  DoNavigation(impl_, [url, headers, method, body = std::move(bytes), number](Impl* impl) {
    impl->api_navigation = true;
    HRESULT hr = E_FAIL;
    Com<ICoreWebView2_2> wv2;
    Com<ICoreWebView2Environment2> env2;
    bool get = method.empty() || method == L"GET";
    if ((!headers.empty() || !get) && impl->webview.As(IID_ICoreWebView2_2, &wv2) &&
        impl->env.As(IID_ICoreWebView2Environment2, &env2)) {
      Com<IStream> stream;
      hr = S_OK;
      if (!get) {
        hr = OwnedStream::Create(body, stream.Put());
      }
      Com<ICoreWebView2WebResourceRequest> request;
      if (SUCCEEDED(hr)) {
        hr = env2->CreateWebResourceRequest(url.c_str(), get ? L"GET" : method.c_str(),
                                            stream.get(), headers.c_str(), request.Put());
      }
      if (SUCCEEDED(hr)) {
        if (number > impl->api_number) impl->api_number = number;
        TraceNavigation(impl->trace_id, "event=navigate api=%lld handed=%lld request-api=1",
                        static_cast<long long>(number), static_cast<long long>(impl->api_number));
        hr = wv2->NavigateWithWebResourceRequest(request.get());
      }
    } else {
      if (number > impl->api_number) impl->api_number = number;
      TraceNavigation(impl->trace_id, "event=navigate api=%lld handed=%lld request-api=0",
                      static_cast<long long>(number), static_cast<long long>(impl->api_number));
      hr = impl->webview->Navigate(url.c_str());
    }
    if (FAILED(hr)) {
      impl->api_navigation = false;
      impl->Report(kFailed, 0, static_cast<int32_t>(hr), L"Navigate " + url + L": " + Hex(hr));
    }
  });
}

void Host::NavigateToString(const std::wstring& html) {
  DoNavigation(impl_, [html](Impl* impl) {
    impl->api_navigation = true;
    HRESULT hr = impl->webview->NavigateToString(html.c_str());
    if (FAILED(hr)) {
      impl->api_navigation = false;
      impl->Report(kFailed, 0, static_cast<int32_t>(hr), L"NavigateToString: " + Hex(hr));
    }
  });
}

void Host::SetBridgeEndpoint(const std::wstring& path) {
  Do(impl_, [path](Impl* impl) {
    CancelBridgeRequests(impl);
    impl->bridge_endpoint.clear();
    size_t prefix = std::wstring(kBridgePrefix).size();
    if (!StartsWith(path, kBridgePrefix) || path.size() <= prefix || path.size() > prefix + 128) return;
    for (size_t i = prefix; i < path.size(); ++i) {
      wchar_t c = path[i];
      if (!((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z')
              || (c >= L'0' && c <= L'9') || c == L'-')) return;
    }
    impl->bridge_endpoint = path;
  });
}

void Host::Run(Command command) {
  auto run = [command](Impl* impl) {
    switch (command) {
      case kReload:
        impl->api_navigation = true;
        impl->webview->Reload();
        break;
      case kStop:
        StopNavigation(impl);
        break;
      case kGoBack:
        impl->api_navigation = true;
        impl->webview->GoBack();
        break;
      case kGoForward:
        impl->api_navigation = true;
        impl->webview->GoForward();
        break;
      case kFocus:
        impl->controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        break;
      case kBlur: {
        // Keyboard focus back to the app's window, if WebView2 has it.
        HWND focus = GetFocus();
        if (focus != nullptr && impl->container != nullptr &&
            (focus == impl->container || IsChild(impl->container, focus))) {
          HWND parent = GetParent(impl->container);
          if (parent != nullptr && parent != g_parking) SetFocus(parent);
        }
        break;
      }
      case kDevTools:
        impl->webview->OpenDevToolsWindow();
        break;
    }
  };
  switch (command) {
    case kReload:
    case kGoBack:
    case kGoForward:
      DoNavigation(impl_, std::move(run));
      break;
    case kStop:
      PostToWebViewThread([impl = impl_, run = std::move(run)] { run(impl.get()); });
      break;
    case kFocus:
    case kBlur:
    case kDevTools:
      Do(impl_, std::move(run));
      break;
  }
}

void Host::SetBounds(HWND parent, int x, int y, int width, int height, int clip_x, int clip_y,
                     int clip_width, int clip_height, bool visible,
                     const std::vector<Shape>& shapes) {
  std::shared_ptr<Impl> shared = impl_;
  PostToWebViewThread([shared, parent, x, y, width, height, clip_x, clip_y, clip_width,
                       clip_height, visible, shapes] {
    Impl* impl = shared.get();
    if (impl->destroyed || impl->container == nullptr) return;
    Reparent(impl, parent);
    bool shown = visible && parent != nullptr && clip_width > 0 && clip_height > 0;
    if (shown) {
      SetWindowPos(impl->container, HWND_TOP, clip_x, clip_y, clip_width, clip_height,
                   SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else {
      ShowWindow(impl->container, SW_HIDE);
    }
    impl->clip = {clip_x, clip_y, clip_x + clip_width, clip_y + clip_height};
    impl->shapes = shapes;
    ApplyRegion(impl);
    impl->bounds = {x - clip_x, y - clip_y, x - clip_x + width, y - clip_y + height};
    impl->visible = shown;
    impl->has_bounds = true;
    ApplyBounds(impl);
    if (impl->controller) impl->controller->NotifyParentWindowPositionChanged();
  });
}

void Host::Park(int64_t id) {
  std::shared_ptr<Impl> shared = impl_;
  PostToWebViewThread([shared, id] {
    Impl* impl = shared.get();
    if (impl->destroyed) return;
    Reparent(impl, nullptr);
    if (impl->container != nullptr) ShowWindow(impl->container, SW_HIDE);
    impl->visible = false;
    if (impl->controller) impl->controller->put_IsVisible(FALSE);
    impl->Report(kParked, id);
  });
}

void Host::SetSettings(const Settings& settings) {
  std::shared_ptr<Impl> shared = impl_;
  PostToWebViewThread([shared, settings] {
    Impl* impl = shared.get();
    if (impl->destroyed) return;
    impl->settings = settings;
    impl->has_settings = true;
    if (impl->ready) ApplySettings(impl);
  });
}

void Host::SetZoom(double factor) {
  Do(impl_, [factor](Impl* impl) { impl->controller->put_ZoomFactor(factor); });
}

void Host::SetBackground(uint32_t argb) {
  Do(impl_, [argb](Impl* impl) {
    if (impl->container != nullptr) {
      SetWindowLongPtrW(impl->container, GWLP_USERDATA, static_cast<LONG_PTR>(argb));
    }
    Com<ICoreWebView2Controller2> c2;
    if (impl->controller.As(IID_ICoreWebView2Controller2, &c2)) {
      COREWEBVIEW2_COLOR color = {static_cast<BYTE>(argb >> 24), static_cast<BYTE>(argb >> 16),
                                  static_cast<BYTE>(argb >> 8), static_cast<BYTE>(argb)};
      // WebView2 takes opaque or fully transparent backgrounds only.
      if (color.A != 0) color.A = 255;
      c2->put_DefaultBackgroundColor(color);
    }
  });
}

void Host::ExecuteScript(const std::wstring& script, int64_t callback_id) {
  std::weak_ptr<Impl> weak = impl_;
  Do(impl_, [script, callback_id, weak](Impl* impl) {
    HRESULT hr = impl->webview->ExecuteScript(
        script.c_str(),
        GESHER_CALLBACK(ICoreWebView2ExecuteScriptCompletedHandler,
                        [weak, callback_id](HRESULT error, LPCWSTR result) -> HRESULT {
                          if (auto impl = weak.lock()) {
                            impl->Report(kScriptResult, callback_id, static_cast<int32_t>(error),
                                         result != nullptr ? result : L"null");
                          }
                          return S_OK;
                        })
            .get());
    if (FAILED(hr)) impl->Report(kScriptResult, callback_id, static_cast<int32_t>(hr), L"null");
  });
}

void Host::SetDocumentScript(const std::wstring& script) {
  DoAfterDocumentScript(impl_, [script](Impl* impl) { ApplyDocumentScript(impl, script); });
}

void Host::RespondToRequest(int64_t id, int32_t status, const std::wstring& reason,
                            const std::wstring& headers, std::vector<uint8_t> body) {
  std::shared_ptr<Impl> shared = impl_;
  SharedBody bytes;
  if (status > 0 && !body.empty()) {
    bytes = std::make_shared<const std::vector<uint8_t>>(std::move(body));
  }
  PostToWebViewThread([shared, id, status, reason, headers, body = std::move(bytes)] {
    Impl* impl = shared.get();
    auto it = impl->requests.find(id);
    TraceNavigation(impl->trace_id, "event=response request=%lld status=%d found=%d bytes=%llu",
                    static_cast<long long>(id), status, it != impl->requests.end(),
                    static_cast<unsigned long long>(body ? body->size() : 0));
    if (it == impl->requests.end()) return;
    Impl::Request r = std::move(it->second);
    impl->requests.erase(it);
    if (r.bridge && (status != 200 || impl->destroyed || !impl->bridge_guarded
            || r.generation != impl->bridge_generation || GetTickCount64() >= r.deadline
            || (body && body->size() > kBridgeBodyLimit))) {
      r.deferral->Complete(); // Keep the response installed before dispatch.
      return;
    }
    if (status > 0 && impl->env && !impl->destroyed) {
      Com<IStream> stream;
      Com<ICoreWebView2WebResourceResponse> response;
      const wchar_t* response_headers = r.bridge
          ? L"Content-Type: application/json; charset=utf-8\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
          : headers.c_str();
      if (SUCCEEDED(OwnedStream::Create(body, stream.Put())) &&
          SUCCEEDED(impl->env->CreateWebResourceResponse(
                        stream.get(), status, reason.c_str(), response_headers, response.Put()))) {
        HRESULT response_hr = r.args->put_Response(response.get());
        TraceNavigation(impl->trace_id, "event=response-applied request=%lld status=%d hr=%ld",
                        static_cast<long long>(id), status, static_cast<long>(response_hr));
      }
    }
    r.deferral->Complete();
  });
}

void Host::CompleteDialog(int64_t id, bool accept, const std::wstring& text) {
  std::shared_ptr<Impl> shared = impl_;
  PostToWebViewThread([shared, id, accept, text] {
    Impl* impl = shared.get();
    auto it = impl->dialogs.find(id);
    if (it == impl->dialogs.end()) return;
    Impl::Dialog d = std::move(it->second);
    impl->dialogs.erase(it);
    if (accept) {
      if (d.kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_PROMPT) d.args->put_ResultText(text.c_str());
      d.args->Accept();
    }
    d.deferral->Complete();
  });
}

void Host::CapturePreview(int64_t callback_id) {
  std::weak_ptr<Impl> weak = impl_;
  Do(impl_, [callback_id, weak](Impl* impl) {
    Com<IStream> stream(SHCreateMemStream(nullptr, 0), /*add_ref=*/false);
    if (!stream) {
      impl->Report(kCapture, callback_id, static_cast<int32_t>(E_OUTOFMEMORY));
      return;
    }
    HRESULT hr = impl->webview->CapturePreview(
        COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, stream.get(),
        GESHER_CALLBACK(ICoreWebView2CapturePreviewCompletedHandler,
                        [weak, callback_id, stream](HRESULT error) -> HRESULT {
                          auto impl = weak.lock();
                          if (!impl) return S_OK;
                          std::vector<uint8_t> png;
                          if (SUCCEEDED(error)) {
                            STATSTG stat = {};
                            stream->Stat(&stat, STATFLAG_NONAME);
                            png.resize(static_cast<size_t>(stat.cbSize.QuadPart));
                            LARGE_INTEGER zero = {};
                            stream->Seek(zero, STREAM_SEEK_SET, nullptr);
                            ULONG read = 0;
                            if (!png.empty()) {
                              stream->Read(png.data(), static_cast<ULONG>(png.size()), &read);
                            }
                            png.resize(read);
                          }
                          impl->Report(kCapture, callback_id, static_cast<int32_t>(error), {}, {},
                                       {}, &png);
                          return S_OK;
                        })
            .get());
    if (FAILED(hr)) impl->Report(kCapture, callback_id, static_cast<int32_t>(hr));
  });
}

void Host::PostWebMessage(const std::wstring& json) {
  Do(impl_, [json](Impl* impl) {
    HRESULT hr = impl->webview->PostWebMessageAsJson(json.c_str());
    if (FAILED(hr)) {
      impl->Report(kFailed, 0, static_cast<int32_t>(hr), L"PostWebMessageAsJson: " + Hex(hr));
    }
  });
}

void Host::CallDevTools(const std::wstring& method, const std::wstring& params_json,
                        int64_t callback_id) {
  std::weak_ptr<Impl> weak = impl_;
  Do(impl_, [method, params_json, callback_id, weak](Impl* impl) {
    HRESULT hr = impl->webview->CallDevToolsProtocolMethod(
        method.c_str(), params_json.empty() ? L"{}" : params_json.c_str(),
        GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
                        [weak, callback_id](HRESULT error, LPCWSTR json) -> HRESULT {
                          // Callback id 0: nobody waits for the result.
                          if (callback_id == 0) return S_OK;
                          if (auto impl = weak.lock()) {
                            impl->Report(kDevToolsResult, callback_id,
                                         static_cast<int32_t>(error),
                                         json != nullptr ? json : L"null");
                          }
                          return S_OK;
                        })
            .get());
    if (FAILED(hr) && callback_id != 0) {
      impl->Report(kDevToolsResult, callback_id, static_cast<int32_t>(hr), L"null");
    }
  });
}

void Host::AuthCommand(const std::wstring& session, const std::wstring& method,
                       const std::wstring& params, int64_t token) {
  auto shared = impl_;
  PostToWebViewThread([shared, session, method, params, token] {
    if (shared->destroyed || shared->closing || !shared->webview) return;
    bool root = session.empty() && (method == L"Target.getTargets"
        || method == L"Target.getTargetInfo" || method == L"Target.attachToTarget"
        || method == L"Target.detachFromTarget" || method == L"Target.setDiscoverTargets"
        || method == L"ServiceWorker.enable" || method == L"ServiceWorker.startWorker");
    bool worker = !session.empty() && shared->auth_sessions.count(session) != 0
        && (method == L"Runtime.runIfWaitingForDebugger" || method == L"Runtime.disable"
            || method == L"Runtime.enable" || method == L"Runtime.addBinding"
            || method == L"Runtime.removeBinding" || method == L"Runtime.evaluate");
    if (!root && !worker) {
      shared->Report(kAuthBridge, token, E_ACCESSDENIED, method, L"", session);
      return;
    }
    std::weak_ptr<Impl> weak = shared;
    auto callback = GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
        [weak, token, method, session](HRESULT status, LPCWSTR json) -> HRESULT {
          auto impl = weak.lock();
          if (impl && !impl->destroyed && !impl->closing) {
            impl->Report(kAuthBridge, token, status, method, json ? json : L"", session);
          }
          return S_OK;
        });
    HRESULT status = E_NOINTERFACE;
    if (root) status = shared->webview->CallDevToolsProtocolMethod(method.c_str(), params.c_str(), callback.get());
    else {
      Com<ICoreWebView2_11> modern;
      if (shared->webview.As(IID_ICoreWebView2_11, &modern)) {
        status = modern->CallDevToolsProtocolMethodForSession(session.c_str(), method.c_str(),
                                                             params.c_str(), callback.get());
      }
    }
    if (FAILED(status)) shared->Report(kAuthBridge, token, status, method, L"", session);
  });
}

void Host::AuthSession(const std::wstring& session, const std::wstring& worker) {
  auto shared = impl_;
  PostToWebViewThread([shared, session, worker] {
    if (shared->destroyed || shared->closing || session.empty() || session.size() > 512) return;
    if (worker.empty()) shared->auth_sessions.erase(session);
    else if (worker.size() <= 512 && (shared->auth_sessions.count(session) != 0
                                    || shared->auth_sessions.size() < 8)) {
      // The Java coordinator authenticated the exact extension target before
      // handing this opaque protocol session to the native transport.
      shared->auth_sessions[session] = worker;
    }
  });
}

void Host::AuthReady(bool ready) {
  auto shared = impl_;
  PostToWebViewThread([shared, ready] {
    if (shared->destroyed || shared->closing) return;
    shared->auth_ready = ready;
    if (!shared->auth_setup_pending) return;
    shared->auth_setup_pending = false;
    shared->auth_setup_deadline = 0;
    StartNetworkObserver(shared);
  });
}

// Continues a Fetch.requestPaused unchanged, by the "requestId" of its JSON.
static void ContinuePausedRequest(Impl* impl, const std::wstring& json) {
  if (!impl->webview) return;
  const std::wstring key = L"\"requestId\":\"";
  size_t at = json.find(key);
  if (at == std::wstring::npos) return;
  at += key.size();
  size_t end = json.find(L'"', at);
  if (end == std::wstring::npos) return;
  std::wstring params = L"{\"requestId\":" + JsonString(json.substr(at, end - at)) + L"}";
  impl->webview->CallDevToolsProtocolMethod(
      L"Fetch.continueRequest", params.c_str(),
      GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
                      [](HRESULT, LPCWSTR) -> HRESULT { return S_OK; })
          .get());
}

void Host::ListenDevTools(const std::wstring& event) {
  std::weak_ptr<Impl> weak = impl_;
  Do(impl_, [event, weak](Impl* impl) {
    if (!impl->listened.insert(event).second) return;
    Com<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
    if (FAILED(impl->webview->GetDevToolsProtocolEventReceiver(event.c_str(), receiver.Put())) ||
        !receiver) {
      return;
    }
    EventRegistrationToken token;
    receiver->add_DevToolsProtocolEventReceived(
        GESHER_CALLBACK(ICoreWebView2DevToolsProtocolEventReceivedEventHandler,
                        [weak, event](ICoreWebView2*,
                                      ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args)
                            -> HRESULT {
                          auto impl = weak.lock();
                          if (!impl) return S_OK;
                          CoString json;
                          args->get_ParameterObjectAsJson(json.Put());
                          if (event == L"Fetch.requestPaused"
                              && (impl->listener == nullptr || impl->destroyed || impl->closing)) {
                            // Report drops it now: continue the request here, or it would
                            // stay paused (a bridge call's XHR would then hold the destroy).
                            ContinuePausedRequest(impl.get(), json.str());
                            return S_OK;
                          }
                          impl->Report(kDevToolsEvent, 0, 0, event, json.str());
                          return S_OK;
                        })
            .get(),
        &token);
    impl->receivers.push_back(std::move(receiver));
  });
}

void Host::CompletePermission(int64_t id, int32_t state, bool remember) {
  std::shared_ptr<Impl> shared = impl_;
  PostToWebViewThread([shared, id, state, remember] {
    Impl::Deferred d;
    if (!shared->Undefer(id, &d)) return;
    Com<ICoreWebView2PermissionRequestedEventArgs> args;
    if (d.args.As(IID_ICoreWebView2PermissionRequestedEventArgs, &args)) {
      Com<ICoreWebView2PermissionRequestedEventArgs3> args3;
      if (args.As(IID_ICoreWebView2PermissionRequestedEventArgs3, &args3)) {
        args3->put_SavesInProfile(remember ? TRUE : FALSE);
      }
      args->put_State(static_cast<COREWEBVIEW2_PERMISSION_STATE>(state));
    }
    d.deferral->Complete();
  });
}

void Host::CompleteNewWindow(int64_t id, Host* window) {
  std::shared_ptr<Impl> opener = impl_;
  auto finish = [opener, id](ICoreWebView2* wv) {
    Impl::Deferred d;
    if (!opener->Undefer(id, &d)) return;
    Com<ICoreWebView2NewWindowRequestedEventArgs> args;
    if (wv != nullptr && !opener->destroyed && !opener->closing && !opener->failed
        && d.args.As(IID_ICoreWebView2NewWindowRequestedEventArgs, &args)) {
      HRESULT hr = args->put_NewWindow(wv);
      if (FAILED(hr)) opener->Report(kFailed, 0, static_cast<int32_t>(hr), L"put_NewWindow: " + Hex(hr));
    }
    d.deferral->Complete();
  };
  if (window == nullptr || !window->impl_) {
    PostToWebViewThread([finish] { finish(nullptr); });
    return;
  }
  std::shared_ptr<Impl> target = window->impl_;
  PostToWebViewThread([target, finish] {
    if (target->destroyed || target->closing || target->failed) {
      finish(nullptr);
      return;
    }
    const uint64_t ticket = ++target->new_window_ticket;
    target->pending_new_windows.emplace(ticket, finish);
    auto after_ready = [ticket](Impl* t) {
      QueueAfterDocumentScript(t, [ticket](Impl* ready) {
        auto found = ready->pending_new_windows.find(ticket);
        if (found == ready->pending_new_windows.end()) return;
        auto complete = std::move(found->second);
        ready->pending_new_windows.erase(found);
        complete(ready->webview.get());
      });
    };
    if (target->ready) after_ready(target.get());
    else target->pending.push_back(std::move(after_ready));
  });
}

void Host::CompleteBasicAuth(int64_t id, bool proceed, const std::wstring& user,
                             const std::wstring& password) {
  std::shared_ptr<Impl> shared = impl_;
  PostToWebViewThread([shared, id, proceed, user, password] {
    Impl::Deferred d;
    if (!shared->Undefer(id, &d)) return;
    Com<ICoreWebView2BasicAuthenticationRequestedEventArgs> args;
    bool main = false;
    if (d.args.As(IID_ICoreWebView2BasicAuthenticationRequestedEventArgs, &args)) {
      CoString uri;
      args->get_Uri(uri.Put());
      main = !shared->auth_pending.empty() && uri.str() == shared->auth_pending;
      Com<ICoreWebView2BasicAuthenticationResponse> response;
      if (proceed && SUCCEEDED(args->get_Response(response.Put())) && response) {
        response->put_UserName(user.c_str());
        response->put_Password(password.c_str());
        if (main) shared->auth_retry = uri.str();
      } else {
        args->put_Cancel(TRUE);
      }
    }
    if (main) {
      shared->auth_pending.clear();
      Impl::Finish held = shared->auth_finish;
      shared->auth_finish = {};
      // Cancelled: the 401 page is what loaded.
      if (!proceed && held.held) {
        shared->Report(kPageFinished, held.http, held.status, held.url,
                       std::to_wstring(held.started_number));
      }
    }
    d.deferral->Complete();
  });
}

void Host::CompleteClientCert(int64_t id, int32_t choice) {
  std::shared_ptr<Impl> shared = impl_;
  PostToWebViewThread([shared, id, choice] {
    Impl::Deferred d;
    if (!shared->Undefer(id, &d)) return;
    Com<ICoreWebView2ClientCertificateRequestedEventArgs> args;
    if (d.args.As(IID_ICoreWebView2ClientCertificateRequestedEventArgs, &args)) {
      if (choice == -2) {
        args->put_Cancel(TRUE);
      } else {
        Com<ICoreWebView2ClientCertificateCollection> list;
        Com<ICoreWebView2ClientCertificate> cert;
        if (choice >= 0 && SUCCEEDED(args->get_MutuallyTrustedCertificates(list.Put())) && list &&
            SUCCEEDED(list->GetValueAtIndex(static_cast<UINT32>(choice), cert.Put())) && cert) {
          args->put_SelectedCertificate(cert.get());
        }
        args->put_Handled(TRUE);
      }
    }
    d.deferral->Complete();
  });
}

void Host::CompleteServerCertError(int64_t id, bool allow) {
  std::shared_ptr<Impl> shared = impl_;
  PostToWebViewThread([shared, id, allow] {
    Impl::Deferred d;
    if (!shared->Undefer(id, &d)) return;
    Com<ICoreWebView2ServerCertificateErrorDetectedEventArgs> args;
    if (d.args.As(IID_ICoreWebView2ServerCertificateErrorDetectedEventArgs, &args)) {
      args->put_Action(allow ? COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_ALWAYS_ALLOW
                             : COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_CANCEL);
    }
    d.deferral->Complete();
  });
}

void Host::Find(int32_t op, const std::wstring& term, bool case_sensitive, bool whole_word) {
  std::weak_ptr<Impl> weak = impl_;
  Do(impl_, [op, term, case_sensitive, whole_word, weak](Impl* impl) {
    auto report = [weak](const wchar_t* what) {
      auto impl = weak.lock();
      if (!impl || !impl->find) return;
      INT32 active = -1, count = 0;
      impl->find->get_ActiveMatchIndex(&active);
      impl->find->get_MatchCount(&count);
      impl->Report(kFind, active, count, what);
    };
    if (!impl->find) {
      Com<ICoreWebView2_28> wv28;
      if (!impl->webview.As(IID_ICoreWebView2_28, &wv28) ||
          FAILED(wv28->get_Find(impl->find.Put())) || !impl->find) {
        impl->find.Reset();
        impl->Report(kFind, -1, 0, L"unsupported");
        return;
      }
      EventRegistrationToken token;
      impl->find->add_MatchCountChanged(
          GESHER_CALLBACK(ICoreWebView2FindMatchCountChangedEventHandler,
                          [report](ICoreWebView2Find*, IUnknown*) -> HRESULT {
                            report(L"count");
                            return S_OK;
                          })
              .get(),
          &token);
      impl->find->add_ActiveMatchIndexChanged(
          GESHER_CALLBACK(ICoreWebView2FindActiveMatchIndexChangedEventHandler,
                          [report](ICoreWebView2Find*, IUnknown*) -> HRESULT {
                            report(L"active");
                            return S_OK;
                          })
              .get(),
          &token);
    }
    switch (op) {
      case kFindStart: {
        Com<ICoreWebView2Environment15> env15;
        Com<ICoreWebView2FindOptions> options;
        if (!impl->env.As(IID_ICoreWebView2Environment15, &env15) ||
            FAILED(env15->CreateFindOptions(options.Put())) || !options) {
          impl->Report(kFind, -1, 0, L"unsupported");
          return;
        }
        options->put_FindTerm(term.c_str());
        options->put_IsCaseSensitive(case_sensitive ? TRUE : FALSE);
        options->put_ShouldMatchWord(whole_word ? TRUE : FALSE);
        options->put_ShouldHighlightAllMatches(TRUE);
        options->put_SuppressDefaultFindDialog(TRUE);
        HRESULT hr = impl->find->Start(
            options.get(), GESHER_CALLBACK(ICoreWebView2FindStartCompletedHandler,
                                           [report](HRESULT) -> HRESULT {
                                             report(L"done");
                                             return S_OK;
                                           })
                               .get());
        if (FAILED(hr)) impl->Report(kFind, -1, 0, L"unsupported");
        break;
      }
      case kFindNext:
        impl->find->FindNext();
        break;
      case kFindPrevious:
        impl->find->FindPrevious();
        break;
      case kFindStop:
        impl->find->Stop();
        break;
    }
  });
}

void Host::ShowFileDialog(int64_t callback_id, bool multiple, const std::wstring& title,
                          const std::wstring& filters) {
  std::shared_ptr<Impl> shared = impl_;
  PostToWebViewThread([shared, callback_id, multiple, title, filters] {
    Impl* impl = shared.get();
    if (impl->destroyed) return;
    HWND owner = impl->container != nullptr ? GetAncestor(impl->container, GA_ROOT) : nullptr;
    if (owner == g_parking) owner = nullptr;
    Com<IFileOpenDialog> dialog;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IFileOpenDialog, reinterpret_cast<void**>(dialog.Put()));
    std::wstring files;
    if (SUCCEEDED(hr)) {
      FILEOPENDIALOGOPTIONS options = 0;
      dialog->GetOptions(&options);
      options |= FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST;
      if (multiple) options |= FOS_ALLOWMULTISELECT;
      dialog->SetOptions(options);
      if (!title.empty()) dialog->SetTitle(title.c_str());
      // "Name|*.a;*.b" lines.
      std::vector<std::wstring> names, specs;
      size_t start = 0;
      while (start < filters.size()) {
        size_t end = filters.find(L'\n', start);
        if (end == std::wstring::npos) end = filters.size();
        std::wstring line = filters.substr(start, end - start);
        size_t bar = line.find(L'|');
        if (bar != std::wstring::npos) {
          names.push_back(line.substr(0, bar));
          specs.push_back(line.substr(bar + 1));
        }
        start = end + 1;
      }
      std::vector<COMDLG_FILTERSPEC> spec;
      for (size_t i = 0; i < names.size(); ++i) spec.push_back({names[i].c_str(), specs[i].c_str()});
      if (!spec.empty()) dialog->SetFileTypes(static_cast<UINT>(spec.size()), spec.data());
      hr = dialog->Show(owner);
      Com<IShellItemArray> items;
      if (SUCCEEDED(hr)) hr = dialog->GetResults(items.Put());
      DWORD count = 0;
      if (SUCCEEDED(hr) && items) items->GetCount(&count);
      for (DWORD i = 0; i < count; ++i) {
        Com<IShellItem> item;
        LPWSTR path = nullptr;
        if (SUCCEEDED(items->GetItemAt(i, item.Put())) && item &&
            SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path != nullptr) {
          if (!files.empty()) files += L"\n";
          files += path;
          CoTaskMemFree(path);
        }
      }
    }
    if (!impl->destroyed) impl->Report(kFileDialog, callback_id, static_cast<int32_t>(hr), files);
  });
}

void Host::SetGlobalCallback(GlobalCallback callback) { g_global_callback = callback; }

bool Host::SetCookie(const std::wstring& url, const Cookie& cookie, int64_t callback_id) {
  (void)url;
  return PostGlobal([cookie, callback_id](const GlobalWork& operation) {
    WithCookieManager(callback_id, [operation, cookie, callback_id](ICoreWebView2CookieManager* cookies) {
      (void)operation;
      Com<ICoreWebView2Cookie> c;
      HRESULT hr = cookies->CreateCookie(cookie.name.c_str(), cookie.value.c_str(),
                                         cookie.domain.c_str(), cookie.path.c_str(), c.Put());
      if (SUCCEEDED(hr)) {
        if (cookie.expires >= 0) c->put_Expires(cookie.expires);
        c->put_IsSecure(cookie.secure ? TRUE : FALSE);
        c->put_IsHttpOnly(cookie.http_only ? TRUE : FALSE);
        hr = cookies->AddOrUpdateCookie(c.get());
      }
      ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(hr), L"");
    });
  });
}

bool Host::GetCookies(const std::wstring& url, int64_t callback_id) {
  return PostGlobal([url, callback_id](const GlobalWork& operation) {
    WithCookieManager(callback_id, [operation, url, callback_id](ICoreWebView2CookieManager* cookies) {
      auto pending = std::make_shared<GlobalCompletion>(operation);
      HRESULT hr = cookies->GetCookies(
          url.c_str(),
          GESHER_CALLBACK(ICoreWebView2GetCookiesCompletedHandler,
                          [pending, callback_id](HRESULT error, ICoreWebView2CookieList* list) -> HRESULT {
                            GlobalWork work = std::move(pending->operation);
                            if (!work) return S_OK;
                            std::wstring out;
                            UINT32 count = 0;
                            if (SUCCEEDED(error) && list != nullptr) list->get_Count(&count);
                            for (UINT32 i = 0; i < count; ++i) {
                              Com<ICoreWebView2Cookie> c;
                              if (FAILED(list->GetValueAtIndex(i, c.Put())) || !c) continue;
                              CoString name, value;
                              c->get_Name(name.Put());
                              c->get_Value(value.Put());
                              if (!out.empty()) out += L"; ";
                              out += name.str() + L"=" + value.str();
                            }
                            ReportGlobal(kGlobalCookies, callback_id, static_cast<int32_t>(error),
                                         out);
                            return S_OK;
                          })
              .get());
      if (FAILED(hr)) {
        GlobalWork work = std::move(pending->operation);
        if (work) ReportGlobal(kGlobalCookies, callback_id, static_cast<int32_t>(hr), L"");
      }
    });
  });
}

bool Host::DeleteCookies(int32_t which, int64_t callback_id) {
  return PostGlobal([which, callback_id](const GlobalWork& operation) {
    WithCookieManager(callback_id, [operation, which, callback_id](ICoreWebView2CookieManager* cookies) {
      (void)operation;
      if (which != 2) {
        HRESULT hr = cookies->DeleteAllCookies();
        ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(hr), L"");
        return;
      }
      // Release the retained COM manager before the final operation lease.
      struct SessionCookies {
        GlobalWork operation;
        Com<ICoreWebView2CookieManager> manager;
      };
      auto pending = std::make_shared<SessionCookies>();
      pending->operation = operation;
      pending->manager = Com<ICoreWebView2CookieManager>(cookies);
      HRESULT hr = cookies->GetCookies(
          L"",
          GESHER_CALLBACK(ICoreWebView2GetCookiesCompletedHandler,
                          [pending, callback_id](HRESULT error,
                                                 ICoreWebView2CookieList* list) -> HRESULT {
                            GlobalWork work = std::move(pending->operation);
                            if (!work) return S_OK;
                            Com<ICoreWebView2CookieManager> manager = std::move(pending->manager);
                            UINT32 count = 0;
                            if (SUCCEEDED(error) && list != nullptr) list->get_Count(&count);
                            for (UINT32 i = 0; i < count; ++i) {
                              Com<ICoreWebView2Cookie> c;
                              BOOL session = FALSE;
                              if (SUCCEEDED(list->GetValueAtIndex(i, c.Put())) && c &&
                                  SUCCEEDED(c->get_IsSession(&session)) && session) {
                                manager->DeleteCookie(c.get());
                              }
                            }
                            manager.Reset();
                            ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(error), L"");
                            return S_OK;
                          })
              .get());
      if (FAILED(hr)) {
        GlobalWork work = std::move(pending->operation);
        if (work) {
          Com<ICoreWebView2CookieManager> manager = std::move(pending->manager);
          manager.Reset();
          ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(hr), L"");
        }
      }
    });
  });
}

bool Host::ClearOriginData(const std::wstring& origin, int64_t callback_id) {
  std::wstring key;
  if (!OriginStorageKey(origin, &key)) return false;
  return PostGlobal([key = std::move(key), callback_id](const GlobalWork& operation) {
    WithCoreWebView([operation, key, callback_id](ICoreWebView2* wv) {
      if (wv == nullptr) {
        ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(E_FAIL), L"");
        return;
      }
      // Chromium AwQuotaManagerBridge::DeleteOriginFramework clears just these
      // quota-managed types. The profile-wide API would erase unrelated origins.
      // Unlike clearDataForOrigin, this method rejects invalid/opaque keys;
      // clearDataForOrigin treats an opaque origin as profile-wide deletion.
      const std::wstring params = L"{\"storageKey\":" + JsonString(key) +
          L",\"storageTypes\":\"file_systems,indexeddb\"}";
      auto pending = std::make_shared<GlobalCompletion>(operation);
      HRESULT hr = wv->CallDevToolsProtocolMethod(
          L"Storage.clearDataForStorageKey", params.c_str(),
          GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
                          [pending, callback_id](HRESULT error, LPCWSTR) -> HRESULT {
                            GlobalWork work = std::move(pending->operation);
                            if (!work) return S_OK;
                            ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(error), L"");
                            return S_OK;
                          })
              .get());
      if (FAILED(hr)) {
        GlobalWork work = std::move(pending->operation);
        if (work) ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(hr), L"");
      }
    });
  });
}

bool Host::ClearBrowsingData(int32_t kinds, int64_t callback_id) {
  return PostGlobal([kinds, callback_id](const GlobalWork& operation) {
    WithCoreWebView([operation, kinds, callback_id](ICoreWebView2* wv) {
      Com<ICoreWebView2> holder(wv);
      Com<ICoreWebView2_13> wv13;
      Com<ICoreWebView2Profile> profile;
      Com<ICoreWebView2Profile2> profile2;
      if (wv == nullptr || !holder.As(IID_ICoreWebView2_13, &wv13) ||
          FAILED(wv13->get_Profile(profile.Put())) || !profile.As(IID_ICoreWebView2Profile2, &profile2)) {
        ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(E_NOINTERFACE), L"");
        return;
      }
      auto pending = std::make_shared<GlobalCompletion>(operation);
      HRESULT hr = profile2->ClearBrowsingData(
          static_cast<COREWEBVIEW2_BROWSING_DATA_KINDS>(kinds),
          GESHER_CALLBACK(ICoreWebView2ClearBrowsingDataCompletedHandler,
                          [pending, callback_id](HRESULT error) -> HRESULT {
                            GlobalWork work = std::move(pending->operation);
                            if (!work) return S_OK;
                            ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(error), L"");
                            return S_OK;
                          })
              .get());
      if (FAILED(hr)) {
        GlobalWork work = std::move(pending->operation);
        if (work) ReportGlobal(kGlobalDone, callback_id, static_cast<int32_t>(hr), L"");
      }
    });
  });
}

}  // namespace gesher::webview
