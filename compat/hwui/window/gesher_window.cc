// Gesher: a top-level Win32 window an Android window is shown in.
// See gesher_window.h.

// The project defines NOGDI for AOSP code; the window paints with GDI. The
// property store (the window's AppUserModelID) needs what
// WIN32_LEAN_AND_MEAN leaves out.
#undef NOGDI
#undef WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <propidl.h>
#include <propsys.h>

#include <sys/eventfd.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "gesher_window.h"
#include "layered_bitmap.h"
#include "input_pane.h"
#include "touchpad_pinch.h"
#include "drop_target.h"
#include "window_frame.h"
#include "../../locale/ui_locale.h"
#include <gesher/binder_endpoint.h>
#include <gesher/drop_mount.h>

namespace gesher {
namespace {

std::atomic<Window::RetireCallback> g_retire_callback{nullptr};

constexpr wchar_t kClassName[] = L"GesherWindow";

void TaskMenuTrace(const char* phase, int items, DWORD error = ERROR_SUCCESS, bool failure = false) {
  wchar_t enabled[2]{};
  if (!failure && (GetEnvironmentVariableW(L"GESHER_TASK_MENU_TRACE", enabled, 2) != 1 || enabled[0] != L'1')) return;
  std::fprintf(stderr, "Gesher task-menu: %s items=%d win32=%lu\n", phase, items, static_cast<unsigned long>(error));
}

std::wstring Widen(const std::string& s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  // What the user's click or key starts often shows a window of another
  // process: a picker or a browser the system server opens (startActivity),
  // another app's window. Windows keeps those behind unless the foreground
  // process allows them: this one is, while the user works in its window.
  if (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP || msg == WM_KEYUP ||
      msg == WM_SYSKEYUP || msg == WM_POINTERUP) {
    AllowSetForegroundWindow(ASFW_ANY);
  }
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
  }
  auto* window = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (window != nullptr) {
    LRESULT r = window->HandleMessage(msg, wparam, lparam);
    if (r != -1) return r;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void RegisterClassOnce() {
  static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
  InitOnceExecuteOnce(
      &once,
      [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
        // Pixels are pixels: the app lays out with its own density.
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof wc;
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = WindowProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        // IDC_* and IDI_* are typed for the ANSI functions without UNICODE.
        wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        wc.hIcon = LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
        wc.lpszClassName = kClassName;
        RegisterClassExW(&wc);
        return TRUE;
      },
      nullptr, nullptr);
}

// IID_IPropertyStore and PKEY_AppUserModel_ID (propkey.h), spelled out: not
// every GUID is in llvm-mingw's libuuid.
const IID kIidPropertyStore = {0x886D8EEB, 0x8CF2, 0x4446,
                               {0x8D, 0x02, 0xCD, 0xBA, 0x1D, 0xBD, 0xCF, 0x99}};
const PROPERTYKEY kAppUserModelId = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};

// shell32's functions, looked up when first used (dalvikvm does not link
// shell32).
void* Shell32(const char* name) {
  static HMODULE module = LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  return module == nullptr ? nullptr : reinterpret_cast<void*>(GetProcAddress(module, name));
}

// The AppUserModelID the process's windows go under on the taskbar: the
// process's explicit one (SetCurrentProcessExplicitAppUserModelID, which app
// processes set from $GESHER_APP_USER_MODEL_ID), else that variable.
std::wstring ProcessAppUserModelId() {
  using GetAppIdFn = HRESULT(WINAPI*)(PWSTR*);
  auto get = reinterpret_cast<GetAppIdFn>(Shell32("GetCurrentProcessExplicitAppUserModelID"));
  PWSTR id = nullptr;
  if (get != nullptr && SUCCEEDED(get(&id)) && id != nullptr) {
    std::wstring out(id);
    CoTaskMemFree(id);
    if (!out.empty()) return out;
  }
  wchar_t env[256];
  DWORD n = GetEnvironmentVariableW(L"GESHER_APP_USER_MODEL_ID", env, 256);
  return n > 0 && n < 256 ? std::wstring(env, n) : std::wstring();
}

// Sets the window's System.AppUserModel.ID (SHGetPropertyStoreForWindow), so
// it groups with the app's Start menu shortcut, as the process's ID does.
HRESULT SetWindowAppUserModelId(HWND hwnd, const std::wstring& id) {
  using GetStoreFn = HRESULT(WINAPI*)(HWND, REFIID, void**);
  auto get = reinterpret_cast<GetStoreFn>(Shell32("SHGetPropertyStoreForWindow"));
  if (get == nullptr) return E_NOTIMPL;
  IPropertyStore* store = nullptr;
  HRESULT hr = get(hwnd, kIidPropertyStore, reinterpret_cast<void**>(&store));
  if (FAILED(hr)) return hr;
  PROPVARIANT value;
  std::memset(&value, 0, sizeof(value));
  size_t bytes = (id.size() + 1) * sizeof(wchar_t);
  value.pwszVal = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
  if (value.pwszVal == nullptr) {
    store->Release();
    return E_OUTOFMEMORY;
  }
  std::memcpy(value.pwszVal, id.c_str(), bytes);
  value.vt = VT_LPWSTR;
  hr = store->SetValue(kAppUserModelId, value);
  if (SUCCEEDED(hr)) hr = store->Commit();
  PropVariantClear(&value);
  store->Release();
  return hr;
}

// The window's System.AppUserModel.ID, or "".
std::wstring WindowAppUserModelId(HWND hwnd) {
  using GetStoreFn = HRESULT(WINAPI*)(HWND, REFIID, void**);
  auto get = reinterpret_cast<GetStoreFn>(Shell32("SHGetPropertyStoreForWindow"));
  IPropertyStore* store = nullptr;
  if (get == nullptr || FAILED(get(hwnd, kIidPropertyStore, reinterpret_cast<void**>(&store)))) {
    return std::wstring();
  }
  PROPVARIANT value;
  std::memset(&value, 0, sizeof(value));
  std::wstring id;
  if (SUCCEEDED(store->GetValue(kAppUserModelId, &value)) && value.vt == VT_LPWSTR &&
      value.pwszVal != nullptr) {
    id = value.pwszVal;
  }
  PropVariantClear(&value);
  store->Release();
  return id;
}

// The screen point where gesher-launch's splash for this app (class
// GesherSplash, the app's AppUserModelID; compat/shell/gesher_launch.cc) has
// its client area: the app's window opens there, where the user saw it start.
bool SplashClientOrigin(const std::wstring& id, POINT* origin) {
  if (id.empty()) return false;
  HWND splash = nullptr;
  while ((splash = FindWindowExW(nullptr, splash, L"GesherSplash", nullptr)) != nullptr) {
    if (!IsWindowVisible(splash) || IsIconic(splash) || WindowAppUserModelId(splash) != id) continue;
    POINT p = {0, 0};
    if (!ClientToScreen(splash, &p)) continue;
    *origin = p;
    return true;
  }
  return false;
}

std::string Narrow(const std::wstring& w) {
  if (w.empty()) return std::string();
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                              nullptr, nullptr);
  std::string out(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr,
                      nullptr);
  return out;
}

constexpr wchar_t kBackStateProp[] = L"GesherBackState";  // 1 hot, 2 pressed
constexpr wchar_t kRtlFrameProp[] = L"GesherRtlFrame";
int BackState(HWND hwnd) {
  return static_cast<int>(reinterpret_cast<intptr_t>(GetPropW(hwnd, kBackStateProp)));
}

void PaintBackBar(HWND hwnd) {
  window_presentation::PaintBackBar(hwnd, BackState(hwnd), GetPropW(hwnd, kRtlFrameProp) != nullptr);
}

void SetBackState(HWND hwnd, int state) {
  if (BackState(hwnd) == state) return;
  if (state != 0) {
    SetPropW(hwnd, kBackStateProp, reinterpret_cast<HANDLE>(static_cast<intptr_t>(state)));
  } else {
    RemovePropW(hwnd, kBackStateProp);
  }
  PaintBackBar(hwnd);
}

struct StartArgs {
  Window* window;
  std::wstring title;
  int width, height;
};

}  // namespace

void Window::AdviseInputPane() {
  if (popup_ || hwnd_ == nullptr) return;
  input_pane_ = InputPane::Attach(hwnd_, input_pane_factory_);
}

void Window::UnadviseInputPane() {
  input_pane_.reset();
}

void Window::AttachTouchpadPinch() {
  if (hwnd_ == nullptr) return;
  touchpad_pinch_ = TouchpadPinch::Attach(
      static_cast<HWND>(hwnd_),
      [this](TouchpadPinch::Phase phase, float x, float y, float scale_factor) {
        WindowEvent e;
        e.time_ms = GetMessageTime();
        e.type = phase == TouchpadPinch::Phase::kBegin    ? WindowEvent::kPinchBegin
                 : phase == TouchpadPinch::Phase::kUpdate ? WindowEvent::kPinchUpdate
                                                          : WindowEvent::kPinchEnd;
        e.x = x;
        e.y = y;
        e.delta = scale_factor;
        e.modifiers = Modifiers();
        Queue(e);
      },
      // A two-finger pan is the wheel scroll Windows gives a window whose
      // touchpad contacts DirectManipulation does not own (WM_MOUSEWHEEL /
      // WM_MOUSEHWHEEL below), in fractional notches.
      [this](float x, float y, float notches_x, float notches_y) {
        WindowEvent e;
        e.time_ms = GetMessageTime();
        e.type = WindowEvent::kWheel;
        e.x = x;
        e.y = y;
        e.delta = notches_y;
        e.delta_x = notches_x;
        e.modifiers = Modifiers();
        Queue(e);
      },
      PixelsPerScrollNotch(DisplayDensityDpi(std::getenv("GESHER_DISPLAY"))));
}

void Window::DetachTouchpadPinch() {
  touchpad_pinch_.reset();
}

void Window::OnInputPane(int left, int top, int right, int bottom) {
  input_pane_screen_[0] = left;
  input_pane_screen_[1] = top;
  input_pane_screen_[2] = right;
  input_pane_screen_[3] = bottom;
  UpdateInputPane();
}

void Window::UpdateInputPane() {
  HWND hwnd = static_cast<HWND>(hwnd_);
  const int* k = input_pane_screen_;
  int covered_top = -1, covered_bottom = 0;
  RECT client;
  if (k[2] > k[0] && k[3] > k[1] && GetClientRect(hwnd, &client) && !IsIconic(hwnd)) {
    POINT origin = {0, 0};
    ClientToScreen(hwnd, &origin);
    const int cl = origin.x, ct = origin.y;
    const int cr = cl + client.right, cb = ct + client.bottom;
    const int t = k[1] > ct ? k[1] : ct, b = k[3] < cb ? k[3] : cb;
    const int l = k[0] > cl ? k[0] : cl, r = k[2] < cr ? k[2] : cr;
    if (b > t && r > l) {
      if (l == cl && r == cr && b == cb) {
        covered_top = t - ct;
        covered_bottom = b - ct;
      } else {
        // A floating/undocked pane is visible but creates no Android edge
        // inset. Preserve that distinction instead of inventing bottom rows.
        covered_top = -2;
      }
    }
  }
  if (covered_top == input_pane_top_ && covered_bottom == input_pane_bottom_) return;
  input_pane_top_ = covered_top;
  input_pane_bottom_ = covered_bottom;
  WindowEvent e;
  e.time_ms = GetMessageTime();
  e.type = WindowEvent::kInputPane;
  e.button = covered_top;
  e.modifiers = covered_bottom;
  QueueOwn(e);  // the window's own, whatever its input route
}

void Window::Minimize() {
  // Not activated, so the window below does not take the focus from another
  // program; WM_SIZE SIZE_MINIMIZED then reports it (kVisibility).
  ShowWindowAsync(static_cast<HWND>(hwnd_), SW_SHOWMINNOACTIVE);
}

int Window::Modifiers() const {
  // Posted messages do not update Windows' keyboard state. Retain each
  // physical modifier separately so releasing one side preserves the other.
  return NormalizeModifiers(held_modifiers_ | ReadModifiers(GetKeyState));
}

Window* Window::Create(const std::string& title_utf8, int width, int height,
                       InputPaneFactory input_pane_factory) {
  auto* window = new Window();
  window->input_pane_factory_ = input_pane_factory;
  return Start(window, title_utf8, width, height);
}

Window* Window::CreatePopup(const std::string& title_utf8, int width, int height,
                            Window* owner) {
  auto* window = new Window();
  window->popup_ = true;
  window->owner_hwnd_ = owner != nullptr ? owner->hwnd_ : nullptr;
  return Start(window, title_utf8, width, height);
}

namespace {
thread_local const char* t_create_failure = nullptr;
thread_local unsigned long t_create_error = 0;
}  // namespace

const char* Window::LastCreateFailure(unsigned long* error) {
  if (error != nullptr) *error = t_create_error;
  return t_create_failure;
}

Window* Window::Start(Window* window, const std::string& title_utf8, int width, int height) {
  t_create_failure = nullptr;
  t_create_error = 0;
  RegisterClassOnce();
  window->event_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  {
    std::lock_guard<std::mutex> lock(window->buffer_mutex_);
    window->client_width_ = width;
    window->client_height_ = height;
    window->ResizeBuffer(width, height);
  }
  auto* args = new StartArgs{window, Widen(title_utf8), width, height};
  DWORD tid = 0;
  HANDLE thread = CreateThread(
      nullptr, 0,
      [](LPVOID p) -> DWORD {
        auto* a = static_cast<StartArgs*>(p);
        a->window->Run(std::move(a->title), a->width, a->height);
        delete a;
        return 0;
      },
      args, 0, &tid);
  if (thread == nullptr) {
    t_create_failure = "CreateThread";
    t_create_error = GetLastError();
    delete args;
    delete window;
    return nullptr;
  }
  window->thread_id_ = tid;
  window->thread_handle_ = thread;
  std::unique_lock<std::mutex> lock(window->create_mutex_);
  window->create_cv_.wait(lock, [window] { return window->created_; });
  if (window->hwnd_ == nullptr) {
    t_create_failure = "CreateWindowEx";
    t_create_error = window->create_error_;
    lock.unlock();
    delete window;
    return nullptr;
  }
  return window;
}

void Window::Run(std::wstring title, int width, int height) {
  // OLE / COM for the window's property store and OLE Drag & Drop, on the window's own thread.
  HRESULT ole = OleInitialize(nullptr);
  HRESULT com = SUCCEEDED(ole) ? ole
                               : CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  // A popup (CreatePopup): no frame, owned, so no taskbar button.
  auto frame = window_presentation::BuildInitialFrame(popup_, width, height);
  const RECT& r = frame.bounds;
  POINT splash;
  if (!popup_ && SplashClientOrigin(ProcessAppUserModelId(), &splash)) {
    frame.x = splash.x + r.left;  // r.left, r.top: minus the frame's left and top
    frame.y = splash.y + r.top;
  }
  HWND hwnd = CreateWindowExW(0, kClassName, title.c_str(), frame.style, frame.x, frame.y, r.right - r.left,
                              r.bottom - r.top, static_cast<HWND>(owner_hwnd_), nullptr,
                              GetModuleHandleW(nullptr), this);
  const DWORD create_error = hwnd == nullptr ? GetLastError() : 0;
  if (hwnd != nullptr && !popup_) {
    // GetSystemMenu creates the window's mutable menu on first use. Initialize
    // it on its own UI thread before publishing the HWND to desktop observers;
    // an external observer must only borrow the already-created native menu.
    HMENU menu = GetSystemMenu(hwnd, FALSE);
    const bool valid_menu = menu != nullptr && IsMenu(menu);
    TaskMenuTrace("initialized", valid_menu ? GetMenuItemCount(menu) : 0,
        valid_menu ? ERROR_SUCCESS : ERROR_INVALID_MENU_HANDLE, !valid_menu);
    if (GesherDesktopRtl()) {
      GesherSetNonclientRtl(hwnd, TRUE);
      SetPropW(hwnd, kRtlFrameProp, reinterpret_cast<HANDLE>(1));
    }
    std::wstring id = ProcessAppUserModelId();
    if (!id.empty() && SUCCEEDED(SetWindowAppUserModelId(hwnd, id))) {
      app_user_model_id_ = Narrow(id);
    }
  }
  std::shared_ptr<gesher::drop_mount::Channel> hosted_drop;
  std::thread hosted_poll;
  if (hwnd != nullptr) {
    const bool guest = gesher::binder_endpoint::Current().IsGuest();
    if (guest) hosted_drop = gesher::drop_mount::Channel::Attach(hwnd);
    if (!guest) {
      gesher::windows::RegisterWindowDropTarget(hwnd);
    } else if (hosted_drop) {
      hosted_poll = std::thread([hosted_drop, hwnd] {
        gesher::drop_mount::Event event;
        while (hosted_drop->Poll(&event)) {
          if (event.action) {
            gesher::windows::DispatchDragToSession(hwnd, static_cast<int>(event.action), event.x, event.y,
                event.paths.empty() ? nullptr : &event.paths, event.text, event.file_drag, true);
          } else {
            Sleep(22);
          }
        }
        if (!hosted_drop->Detached()) hosted_drop->Close();
      });
    }
  }
  {
    std::lock_guard<std::mutex> lock(create_mutex_);
    hwnd_ = hwnd;
    create_error_ = create_error;
  }
  // CreateWindowEx with CW_USEDEFAULT can clamp an initial top-level window
  // to the desktop work area. The Android display/requested client size must
  // still be exact, including on the hosted runners' small desktops.
  if (hwnd != nullptr) SetClientSize(width, height);
  {
    std::lock_guard<std::mutex> lock(create_mutex_);
    created_ = true;
  }
  create_cv_.notify_all();
  if (hwnd != nullptr) {
    if (SUCCEEDED(com)) {
      AdviseInputPane();
      AttachTouchpadPinch();
    }
    // Not GetMessage: once a WebView2 window is a child of this one, its
    // process's input queue is attached to this thread's, and GetMessage may
    // sleep with input queued (the wake bits were seen, or taken, by the
    // other thread: a click waited until something was posted; webview2
    // track). MWMO_INPUTAVAILABLE wakes for input already in the queue, and
    // the timeout is a backstop: no input waits longer than it.
    MSG msg;
    bool quit = false;
    while (!quit) {
      MsgWaitForMultipleObjectsEx(0, nullptr, 50, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
      while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
          quit = true;
          break;
        }
        // TSF must see a key before TranslateMessage queues its WM_CHAR. Only
        // our own subclass receives the synchronous stack-local MSG pointer.
        if (msg.hwnd == hwnd && GetPropW(hwnd, L"GesherImeWindow") != nullptr &&
            (msg.message == WM_KEYDOWN || msg.message == WM_KEYUP ||
             msg.message == WM_SYSKEYDOWN || msg.message == WM_SYSKEYUP) &&
            SendMessageW(hwnd, RegisterWindowMessageW(L"GesherImeFilterKey"), 0,
                         reinterpret_cast<LPARAM>(&msg)) != 0) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
    }
  }
  layered_bitmap_.reset();
  DetachTouchpadPinch();
  if (hosted_drop) {
    hosted_drop->Detach();
    hosted_poll.join();
  } else if (hwnd != nullptr) {
    gesher::windows::RevokeWindowDropTarget(hwnd);
  }
  if (SUCCEEDED(ole)) {
    OleUninitialize();
  } else if (SUCCEEDED(com)) {
    CoUninitialize();
  }
}

void Window::SetRetireCallback(RetireCallback callback) {
  g_retire_callback.store(callback, std::memory_order_release);
}

Window::~Window() {
  // Retire UIA admission before waiting for the owner STA. The callback
  // captures no Window lifetime and performs no Java/JNI call.
  auto retire = g_retire_callback.load(std::memory_order_acquire);
  if (retire != nullptr && hwnd_ != nullptr) retire(hwnd_);
  Unregister();  // no route or anchor names it any more
  if (hwnd_ != nullptr) {
    // DestroyWindow must run on the window's thread.
    PostMessageW(static_cast<HWND>(hwnd_), WM_APP, 0, 0);
  }
  if (thread_handle_ != nullptr) {
    WaitForSingleObject(thread_handle_, INFINITE);
    CloseHandle(thread_handle_);
  }
  if (event_fd_ >= 0) close(event_fd_);
  if (icon_big_ != nullptr) DestroyIcon(static_cast<HICON>(icon_big_));
  if (icon_small_ != nullptr) DestroyIcon(static_cast<HICON>(icon_small_));
}

bool Window::SetIcon(const std::string& ico_path_utf8) {
  std::wstring path = Widen(ico_path_utf8);
  HICON big = static_cast<HICON>(LoadImageW(nullptr, path.c_str(), IMAGE_ICON,
                                            GetSystemMetrics(SM_CXICON),
                                            GetSystemMetrics(SM_CYICON), LR_LOADFROMFILE));
  HICON little = static_cast<HICON>(LoadImageW(nullptr, path.c_str(), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_LOADFROMFILE));
  if (big == nullptr && little == nullptr) return false;
  HWND hwnd = static_cast<HWND>(hwnd_);
  // WM_SETICON from another thread is sent to the window's thread. The
  // window uses the icons until it is destroyed, so they live as long.
  if (big != nullptr) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big));
  if (little != nullptr) {
    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(little));
  }
  std::lock_guard<std::mutex> lock(create_mutex_);
  if (icon_big_ != nullptr) DestroyIcon(static_cast<HICON>(icon_big_));
  if (icon_small_ != nullptr) DestroyIcon(static_cast<HICON>(icon_small_));
  icon_big_ = big;
  icon_small_ = little;
  return true;
}

void Window::Show() {
  offscreen_ = false;
  HWND hwnd = static_cast<HWND>(hwnd_);
  ShowWindow(hwnd, SW_SHOWNORMAL);
  SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
  SetForegroundWindow(hwnd);
}

void Window::Restore() {
  offscreen_ = false;
  HWND hwnd = static_cast<HWND>(hwnd_);
  // A user restore can overtake the Java visibility notification. SW_RESTORE on
  // an already maximized window would unmaximize it, so only restore an icon.
  if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
  SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
  SetForegroundWindow(hwnd);
}

void Window::Hide() {
  ShowWindowAsync(static_cast<HWND>(hwnd_), SW_HIDE);
}

void Window::ShowOffscreen() {
  HWND hwnd = static_cast<HWND>(hwnd_);
  // A tool window (no taskbar button) left of the virtual screen, shown
  // without activation: off the desktop, but drawn and composed like any
  // shown window (PrintWindow reads nothing back from a hidden one).
  offscreen_ = true;
  SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                    GetWindowLongPtrW(hwnd, GWL_EXSTYLE) | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE);
  RECT r;
  GetWindowRect(hwnd, &r);
  int x = GetSystemMetrics(SM_XVIRTUALSCREEN) - (r.right - r.left) - 64;
  int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
  SetWindowPos(hwnd, HWND_BOTTOM, x, y, 0, 0,
               SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
}

void Window::SetResizable(bool resizable) {
  HWND hwnd = static_cast<HWND>(hwnd_);
  LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  const LONG_PTR frame = WS_THICKFRAME | WS_MAXIMIZEBOX;
  style = resizable ? (style | frame) : (style & ~frame);
  SetWindowLongPtrW(hwnd, GWL_STYLE, style);
  SetClientSize(width(), height());  // the frame changed; keep the client area
}

void Window::SetClientSize(int width, int height) {
  HWND hwnd = static_cast<HWND>(hwnd_);
  RECT r = window_presentation::ClientFrameRect(hwnd, popup_, width, height);
  // SetWindowPos from another thread waits for the window's thread, which
  // handles WM_SIZE (the new client size) before it returns.
  SetWindowPos(hwnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top,
               SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

void Window::SetMinClientSize(int width, int height) {
  min_client_width_ = width > 0 ? width : 0;
  min_client_height_ = height > 0 ? height : 0;
}

void Window::SetTitle(const std::string& title_utf8) {
  // SetWindowTextW from another thread sends WM_SETTEXT to the window's
  // thread and waits; the title is copied there.
  SetWindowTextW(static_cast<HWND>(hwnd_), Widen(title_utf8).c_str());
}

void Window::SetTaskMenu(const std::vector<std::string>& labels_utf8, int checked) {
  {
    std::lock_guard<std::mutex> lock(task_menu_mutex_);
    task_menu_.clear();
    for (const std::string& label : labels_utf8) {
      if (static_cast<int>(task_menu_.size()) == kTaskMenuMax) break;
      task_menu_.push_back(Widen(label));
    }
    task_menu_checked_ = checked;
  }
  if (hwnd_ != nullptr) {
    const BOOL posted = PostMessageW(static_cast<HWND>(hwnd_), kMsgTaskMenu, 0, 0);
    TaskMenuTrace("post", static_cast<int>(labels_utf8.size()), posted ? ERROR_SUCCESS : GetLastError(), !posted);
  }
}

void Window::ApplyTaskMenu() {
  HMENU menu = GetSystemMenu(static_cast<HWND>(hwnd_), FALSE);
  if (menu == nullptr) { TaskMenuTrace("system-menu-unavailable", 0, GetLastError(), true); return; }
  for (int i = 0; i < task_menu_shown_; i++) {
    DeleteMenu(menu, kTaskMenuFirst + 16 * i, MF_BYCOMMAND);
  }
  if (task_menu_shown_ > 0) DeleteMenu(menu, kTaskMenuSeparator, MF_BYCOMMAND);
  task_menu_shown_ = 0;
  std::vector<std::wstring> labels;
  int checked;
  {
    std::lock_guard<std::mutex> lock(task_menu_mutex_);
    labels = task_menu_;
    checked = task_menu_checked_;
  }
  if (labels.empty()) { TaskMenuTrace("cleared", GetMenuItemCount(menu)); return; }
  int n = static_cast<int>(labels.size());
  for (int i = 0; i < n; i++) {
    UINT flags = MF_BYPOSITION | MF_STRING | (i == checked ? MF_CHECKED : MF_UNCHECKED);
    if (!InsertMenuW(menu, i, flags, kTaskMenuFirst + 16 * i, labels[i].c_str())) {
      TaskMenuTrace("insert-failed", i, GetLastError(), true); return;
    }
    task_menu_shown_++;
  }
  if (!InsertMenuW(menu, n, MF_BYPOSITION | MF_SEPARATOR, kTaskMenuSeparator, nullptr))
    TaskMenuTrace("separator-failed", n, GetLastError(), true);
  TaskMenuTrace("applied", GetMenuItemCount(menu));
}

void Window::ResizeBuffer(int width, int height) {
  if (width < 1) width = 1;
  if (height < 1) height = 1;
  if (width == buffer_width_ && height == buffer_height_) return;
  std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4, 0xff);
  // Keep what overlaps, so a repaint before the next frame shows the old one.
  for (int y = 0; y < height && y < buffer_height_; y++) {
    std::memcpy(&pixels[static_cast<size_t>(y) * width * 4],
                &pixels_[static_cast<size_t>(y) * buffer_width_ * 4],
                static_cast<size_t>(width < buffer_width_ ? width : buffer_width_) * 4);
  }
  pixels_.swap(pixels);
  buffer_width_ = width;
  buffer_height_ = height;
  ++buffer_version_;
  layered_full_dirty_ = true;
}

uint8_t* Window::Lock(int* width, int* height, int* stride, uint64_t* version) {
  buffer_mutex_.lock();
  ResizeBuffer(client_width_, client_height_);
  *width = buffer_width_;
  *height = buffer_height_;
  *stride = buffer_width_;
  if (version != nullptr) *version = buffer_version_;
  return pixels_.data();
}

void Window::Unlock() {
  ++buffer_version_;
  layered_full_dirty_ = true;
  buffer_mutex_.unlock();
}

void Window::UnlockAndPost(const PixelRect* dirty) {
  PixelRect damage = dirty != nullptr ? dirty->Clip(buffer_width_, buffer_height_) : PixelRect{};
  const bool full = damage.empty();
  if (full) layered_full_dirty_ = true;
  else layered_dirty_.Unite(damage);
  ++buffer_version_;
  frames_++;
  buffer_mutex_.unlock();
  if (translucent_) {
    // A layered window shows what UpdateLayeredWindow gives it, on its thread.
    PostMessageW(static_cast<HWND>(hwnd_), kMsgPresentLayered, 0, 0);
    return;
  }
  RECT rect = {damage.left, damage.top, damage.right, damage.bottom};
  InvalidateRect(static_cast<HWND>(hwnd_), full ? nullptr : &rect, FALSE);
}

int Window::width() const {
  std::lock_guard<std::mutex> lock(buffer_mutex_);
  return client_width_;
}

int Window::height() const {
  std::lock_guard<std::mutex> lock(buffer_mutex_);
  return client_height_;
}

void Window::Paint(void* hdc_ptr) {
  HDC hdc = static_cast<HDC>(hdc_ptr);
  std::lock_guard<std::mutex> lock(buffer_mutex_);
  BITMAPINFO bmi = {};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = buffer_width_;
  bmi.bmiHeader.biHeight = -buffer_height_;  // top-down
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  // Dimmed behind a dialog (SetDim), else the buffer as it is.
  SetDIBitsToDevice(hdc, 0, 0, buffer_width_, buffer_height_, 0, 0, 0, buffer_height_,
                    DimmedPixels(), &bmi, DIB_RGB_COLORS);
}

bool Window::PrintClient(std::vector<uint32_t>* out, int* width, int* height) {
  HWND hwnd = static_cast<HWND>(hwnd_);
  RECT rc;
  if (!GetClientRect(hwnd, &rc)) return false;
  int w = rc.right - rc.left, h = rc.bottom - rc.top;
  if (w < 1 || h < 1) return false;
  HDC screen = GetDC(nullptr);
  HDC dc = CreateCompatibleDC(screen);
  BITMAPINFO bmi = {};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = w;
  bmi.bmiHeader.biHeight = -h;  // top-down
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP bmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  bool ok = false;
  if (bmp != nullptr) {
    HGDIOBJ old = SelectObject(dc, bmp);
    std::memset(bits, 0, static_cast<size_t>(w) * h * 4);
    ok = PrintWindow(hwnd, dc, PW_CLIENTONLY) != 0;
    GdiFlush();
    out->assign(static_cast<uint32_t*>(bits), static_cast<uint32_t*>(bits) + static_cast<size_t>(w) * h);
    SelectObject(dc, old);
    DeleteObject(bmp);
  }
  DeleteDC(dc);
  ReleaseDC(nullptr, screen);
  *width = w;
  *height = h;
  return ok;
}

void Window::ReadBackBuffer(std::vector<uint32_t>* out, int* width, int* height) {
  std::lock_guard<std::mutex> lock(buffer_mutex_);
  const uint32_t* p = reinterpret_cast<const uint32_t*>(pixels_.data());
  out->assign(p, p + static_cast<size_t>(buffer_width_) * buffer_height_);
  *width = buffer_width_;
  *height = buffer_height_;
}

void Window::Queue(const WindowEvent& event) {
  if (RouteEvent(event)) return;  // another window's input now (SetInputRoute)
  QueueOwn(event);
}

void Window::QueueOwn(const WindowEvent& event) {
  {
    std::lock_guard<std::mutex> lock(event_mutex_);
    events_.push_back(event);
  }
  event_cv_.notify_all();
  if (event_fd_ >= 0) eventfd_write(event_fd_, 1);
}

bool Window::PollEvent(WindowEvent* event) {
  std::lock_guard<std::mutex> lock(event_mutex_);
  if (events_.empty()) {
    if (event_fd_ >= 0) {
      eventfd_t ignored;
      eventfd_read(event_fd_, &ignored);  // nonblocking: clears the count
    }
    return false;
  }
  *event = events_.front();
  events_.pop_front();
  return true;
}

bool Window::WaitEvent(WindowEvent* event, int timeout_ms) {
  {
    std::unique_lock<std::mutex> lock(event_mutex_);
    if (!event_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                            [this] { return !events_.empty(); })) {
      return false;
    }
  }
  return PollEvent(event);
}

intptr_t Window::HandleMessage(unsigned msg, uintptr_t wparam, intptr_t lparam) {
  HWND hwnd = static_cast<HWND>(hwnd_);
  WindowEvent e;
  e.time_ms = GetMessageTime();
  intptr_t popup_result = 0;
  if (HandlePopupMessage(msg, wparam, lparam, &popup_result)) return popup_result;
  switch (msg) {
    case WM_APP:
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      UnadviseInputPane();
      DetachTouchpadPinch();
      PostQuitMessage(0);
      return 0;
    case kMsgInputPane: {
      // The touch keyboard's rows on the screen (0, 0: hidden), across the
      // virtual screen.
      const int top = static_cast<int>(wparam), bottom = static_cast<int>(lparam);
      const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
      const int right = left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
      if (bottom > top) {
        OnInputPane(left, top, right, bottom);
      } else {
        OnInputPane(0, 0, 0, 0);
      }
      return 0;
    }
    case kMsgInputPaneChanged: {
      if (input_pane_ != nullptr) {
        int rectangle[4];
        input_pane_->Screen(rectangle);
        OnInputPane(rectangle[0], rectangle[1], rectangle[2], rectangle[3]);
      }
      return 0;
    }
    case WM_MOVE:
      if (input_pane_screen_[3] > input_pane_screen_[1]) UpdateInputPane();
      return -1;
    case WM_NCCALCSIZE:
    case WM_NCHITTEST:
      if (popup_) return -1;
      return window_presentation::FrameMessage(hwnd, msg, wparam, lparam);
    case WM_NCPAINT:
    case WM_NCACTIVATE: {
      if (popup_) return -1;
      LRESULT r = DefWindowProcW(hwnd, msg, wparam, lparam);
      PaintBackBar(hwnd);
      return r;
    }
    case WM_SYSCOLORCHANGE:
    case WM_SETTINGCHANGE:
      if (!popup_) PaintBackBar(hwnd);
      return -1;
    case WM_NCDESTROY:
      RemovePropW(hwnd, kRtlFrameProp);
      return -1;
    case WM_NCMOUSEMOVE:
      if (popup_) return -1;
      if (wparam == static_cast<WPARAM>(window_presentation::kHitBack)) {
        TRACKMOUSEEVENT track = {sizeof track, TME_LEAVE | TME_NONCLIENT, hwnd, 0};
        TrackMouseEvent(&track);
        if (BackState(hwnd) == 0) SetBackState(hwnd, 1);
      } else {
        SetBackState(hwnd, 0);
      }
      return -1;
    case WM_NCMOUSELEAVE:
      if (popup_) return -1;
      SetBackState(hwnd, 0);
      return -1;
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
      if (popup_ || wparam != static_cast<WPARAM>(window_presentation::kHitBack)) return -1;
      SetBackState(hwnd, 2);
      return 0;
    case WM_NCLBUTTONUP:
      if (popup_ || wparam != static_cast<WPARAM>(window_presentation::kHitBack)) return -1;
      if (BackState(hwnd) == 2) {
        // Back, pressed and released (KEYCODE_BACK: VK_BROWSER_BACK).
        e.type = WindowEvent::kKeyDown;
        e.key = VK_BROWSER_BACK;
        e.scan = 0x16a;  // E0 6A
        Queue(e);
        e.type = WindowEvent::kKeyUp;
        Queue(e);
      }
      SetBackState(hwnd, 1);
      return 0;
    case WM_CLOSE:
      e.type = WindowEvent::kClose;
      Queue(e);
      return 0;  // the app decides
    case kMsgTaskMenu:
      if (!popup_) ApplyTaskMenu();
      return 0;
    case WM_SYSCOMMAND: {
      // A task of the window menu's list (ADR 0088): the app brings it forward.
      const unsigned command = static_cast<unsigned>(wparam) & 0xFFF0;
      if (popup_ || command < kTaskMenuFirst
          || command >= kTaskMenuFirst + 16 * kTaskMenuMax) {
        return -1;
      }
      e.type = WindowEvent::kTaskMenu;
      e.button = static_cast<int32_t>((command - kTaskMenuFirst) / 16);
      QueueOwn(e);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      Paint(hdc);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_PRINTCLIENT:
      Paint(reinterpret_cast<HDC>(wparam));
      return 0;
    case WM_WINDOWPOSCHANGING: {
      // DefWindowProc applies the minimum and maximum sizes first.
      LRESULT r = DefWindowProcW(hwnd, msg, wparam, lparam);
      auto* pos = reinterpret_cast<WINDOWPOS*>(lparam);
      if (offscreen_ && !(pos->flags & SWP_NOSIZE)) {
        // A window shown off the desktop stays left of the virtual screen as
        // it grows: where it reaches onto the desktop, Windows paints only
        // that part (PrintWindow then reads the rest stale).
        RECT wr;
        GetWindowRect(hwnd, &wr);
        const int x = (pos->flags & SWP_NOMOVE) ? wr.left : pos->x;
        const int limit = GetSystemMetrics(SM_XVIRTUALSCREEN) - 64;
        if (x + pos->cx > limit) {
          pos->x = limit - pos->cx;
          pos->y = (pos->flags & SWP_NOMOVE) ? wr.top : pos->y;
          pos->flags &= ~SWP_NOMOVE;
        }
      }
      return r;
    }
    case WM_GETMINMAXINFO: {
      // Allow windows larger than the screen (a phone-sized window on a
      // small CI desktop).
      auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
      info->ptMaxTrackSize.x = 16384;
      info->ptMaxTrackSize.y = 16384;
      // The app's minimum (SetMinClientSize), as a window size.
      const int min_w = min_client_width_, min_h = min_client_height_;
      if (min_w > 0 || min_h > 0) {
        RECT r = window_presentation::ClientFrameRect(hwnd, popup_, min_w, min_h);
        if (min_w > 0) info->ptMinTrackSize.x = r.right - r.left;
        if (min_h > 0) info->ptMinTrackSize.y = r.bottom - r.top;
      }
      return 0;
    }
    case WM_SIZE: {
      // Minimized and restored: the app's lifecycle follows (docs/lifecycle.md).
      if (wparam == SIZE_MINIMIZED) {
        if (!minimized_) {
          minimized_ = true;
          e.type = WindowEvent::kVisibility;
          e.button = 0;
          Queue(e);
        }
        return 0;
      }
      if (minimized_) {
        minimized_ = false;
        WindowEvent restored = e;
        restored.type = WindowEvent::kVisibility;
        restored.button = 1;
        Queue(restored);
      }
      int w = LOWORD(lparam), h = HIWORD(lparam);
      bool changed;
      {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        changed = w != client_width_ || h != client_height_;
        client_width_ = w;
        client_height_ = h;
      }
      if (changed && created_) {
        e.type = WindowEvent::kResize;
        e.width = w;
        e.height = h;
        Queue(e);
      }
      if (input_pane_screen_[3] > input_pane_screen_[1]) UpdateInputPane();
      if (touchpad_pinch_ != nullptr) touchpad_pinch_->OnResize(w, h);
      return 0;
    }
    case WM_ACTIVATE:
      if (LOWORD(wparam) != WA_INACTIVE && HIWORD(wparam) == 0) {
        e.type = WindowEvent::kActivated;
        Queue(e);
      }
      return -1;  // DefWindowProc retains normal keyboard-focus behavior.
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
      if (msg == WM_KILLFOCUS) {
        held_modifiers_ = 0;  // their key-up messages go elsewhere
        // The focus loss below cancels the pinch (ACTION_CANCEL), not ends it.
        if (touchpad_pinch_ != nullptr) touchpad_pinch_->Cancel(/*emit_end=*/false);
      }
      e.type = WindowEvent::kFocus;
      e.button = msg == WM_SETFOCUS;
      Queue(e);
      return 0;
    case WM_CAPTURECHANGED:
      // SetCapture can notify the previous owner even when it is also the
      // new owner. A same-window notification does not end the gesture.
      if (reinterpret_cast<HWND>(lparam) == hwnd) return 0;
      [[fallthrough]];
    case WM_CANCELMODE:
      if (msg == WM_CANCELMODE && touchpad_pinch_ != nullptr) {
        touchpad_pinch_->Cancel();
      }
      if (buttons_ != 0) {
        // A modal window or another capture owner may receive the button-up.
        // Retire the gesture before Queue/DefWindowProc can reenter us. A normal
        // final button-up has already cleared buttons_ before ReleaseCapture.
        buttons_ = 0;
        e.type = WindowEvent::kMouseCancel;
        e.modifiers = Modifiers();
        Queue(e);
      }
      // WM_CANCELMODE must still let DefWindowProc cancel menu/scroll tracking
      // and release capture. Never try to reacquire it in WM_CAPTURECHANGED.
      return msg == WM_CANCELMODE ? -1 : 0;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP: {
      bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN;
      int button = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP)   ? 1
                   : (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? 2
                                                                    : 4;
      buttons_ = down ? (buttons_ | button) : (buttons_ & ~button);
      if (buttons_ != 0) {
        if (GetCapture() != hwnd) SetCapture(hwnd);
      } else {
        ReleaseCapture();
      }
      e.type = down ? WindowEvent::kMouseDown : WindowEvent::kMouseUp;
      e.x = static_cast<float>(GET_X_LPARAM(lparam));
      e.y = static_cast<float>(GET_Y_LPARAM(lparam));
      e.button = button;
      e.modifiers = Modifiers();
      Queue(e);
      return 0;
    }
    case WM_MOUSEMOVE:
      if (!tracking_leave_) {
        // One WM_MOUSELEAVE when the pointer leaves the client area.
        TRACKMOUSEEVENT track = {sizeof track, TME_LEAVE, hwnd, 0};
        tracking_leave_ = TrackMouseEvent(&track) != 0;
      }
      e.type = WindowEvent::kMouseMove;
      e.x = static_cast<float>(GET_X_LPARAM(lparam));
      e.y = static_cast<float>(GET_Y_LPARAM(lparam));
      e.button = buttons_;
      e.modifiers = Modifiers();
      Queue(e);
      return 0;
    case WM_MOUSEWHEEL: {
      POINT p = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};  // screen coordinates
      ScreenToClient(hwnd, &p);
      e.type = WindowEvent::kWheel;
      e.x = static_cast<float>(p.x);
      e.y = static_cast<float>(p.y);
      e.delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wparam)) / WHEEL_DELTA;
      // MK_CONTROL is Windows' Ctrl state for this wheel message (a touchpad
      // driver may set it without a key press): META_CTRL_ON on the scroll.
      int mods = Modifiers();
      if ((GET_KEYSTATE_WPARAM(wparam) & MK_CONTROL) != 0) mods |= kModifierCtrl;
      e.modifiers = NormalizeModifiers(mods);
      Queue(e);
      return 0;
    }
    case WM_MOUSEHWHEEL: {
      POINT p = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};  // screen coordinates
      ScreenToClient(hwnd, &p);
      e.type = WindowEvent::kWheel;
      e.x = static_cast<float>(p.x);
      e.y = static_cast<float>(p.y);
      e.delta_x = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wparam)) / WHEEL_DELTA;
      e.modifiers = Modifiers();
      Queue(e);
      return 0;
    }
    case WM_MOUSELEAVE:
      tracking_leave_ = false;
      e.type = WindowEvent::kMouseLeave;
      e.modifiers = Modifiers();
      Queue(e);
      return 0;
    case DM_POINTERHITTEST:
      return (touchpad_pinch_ != nullptr && touchpad_pinch_->OnPointerHitTest(wparam)) ? 0 : -1;
    case WM_TIMER:
      if (wparam == TouchpadPinch::kTimerId && touchpad_pinch_ != nullptr) {
        touchpad_pinch_->OnTimer();
        return 0;
      }
      return -1;
    // Touch and pen contacts (docs/input.md). The mouse and touchpads keep
    // their mouse messages (EnableMouseInPointer is off); a Precision
    // Touchpad's two-finger scroll and pinch come from DirectManipulation
    // (DM_POINTERHITTEST above). A pointer Windows
    // does not know, as in a posted message, is taken as a finger.
    case WM_POINTERDOWN:
    case WM_POINTERUPDATE:
    case WM_POINTERUP:
    case WM_POINTERCAPTURECHANGED: {
      UINT32 id = GET_POINTERID_WPARAM(wparam);
      POINTER_INPUT_TYPE type = PT_TOUCH;
      if (GetPointerType(id, &type) && type != PT_TOUCH && type != PT_PEN) return -1;
      if (msg == WM_POINTERUPDATE && !IS_POINTER_INCONTACT_WPARAM(wparam)) return 0;  // hovering
      if (msg == WM_POINTERCAPTURECHANGED) {
        e.type = WindowEvent::kTouchCancel;
      } else {
        POINT p = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};  // screen coordinates
        ScreenToClient(hwnd, &p);
        e.x = static_cast<float>(p.x);
        e.y = static_cast<float>(p.y);
        e.type = msg == WM_POINTERDOWN ? WindowEvent::kTouchDown
                 : msg == WM_POINTERUP ? WindowEvent::kTouchUp
                                       : WindowEvent::kTouchMove;
      }
      e.pointer = static_cast<int32_t>(id);
      e.tool = type == PT_PEN ? 2 : 1;
      e.modifiers = Modifiers();
      Queue(e);
      return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {
      bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
      if (int bit = ModifierForVirtualKey(static_cast<int32_t>(wparam),
                                          static_cast<int32_t>((lparam >> 16) & 0x1ff))) {
        held_modifiers_ = down ? (held_modifiers_ | bit) : (held_modifiers_ & ~bit);
      }
      e.type = down ? WindowEvent::kKeyDown : WindowEvent::kKeyUp;
      e.key = static_cast<int32_t>(wparam);
      e.scan = static_cast<int32_t>((lparam >> 16) & 0x1ff);
      e.repeat = down && (lparam & (1 << 30)) ? 1 : 0;
      e.modifiers = Modifiers();
      Queue(e);
      // Alt+F4 and the system menu keep working.
      return msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP ? -1 : 0;
    }
    case WM_CHAR:
      e.type = WindowEvent::kChar;
      e.ch = static_cast<uint32_t>(wparam);
      e.modifiers = Modifiers();
      Queue(e);
      return 0;
    default:
      return -1;  // DefWindowProc
  }
}

}  // namespace gesher
