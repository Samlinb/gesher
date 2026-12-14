/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 *
 * One non-activating, short-lived heads-up surface at a time. This is never
 * the notification store. Windows Action Center retains the real toast and
 * its actions, and every click here takes the existing native activation path.
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "android_heads_up.h"
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

extern "C" void gesher_toast_activated(const wchar_t*, const wchar_t*,
                                       const wchar_t*, const wchar_t*);
extern "C" int gesher_toast_enabled(const wchar_t*);

namespace gesher {
namespace windows {
namespace {
constexpr UINT kCommand = WM_APP + 41;
constexpr UINT_PTR kExpire = 71;
constexpr int kMargin = 20;
constexpr int kWidth = 390;
constexpr int kMaxQueued = 8;

std::mutex g_start_lock;
std::atomic<HWND> g_dispatch{nullptr};
HANDLE g_thread = nullptr;                // one process-lifetime message thread
HWND g_popup = nullptr;                   // accessed on the UI thread only
std::deque<HeadsUpRequest> g_pending;      // UI thread only
std::unique_ptr<HeadsUpRequest> g_current;
int g_width = kWidth;
int g_height = 155;
bool g_gdi_ready = false;

const wchar_t* W(const std::u16string& s) {
  return reinterpret_cast<const wchar_t*>(s.c_str());  // Windows UTF-16
}
std::wstring WString(const std::u16string& s) {
  return std::wstring(s.begin(), s.end());
}
bool Rtl(const std::u16string& text) {
  for (char16_t c : text)
    if ((c >= 0x0590 && c <= 0x08ff) || (c >= 0xfb1d && c <= 0xfdff))
      return true;
  return false;
}
bool Same(const HeadsUpRequest& a, const HeadsUpRequest& b) {
  return a.app_id == b.app_id && a.tag == b.tag && a.group == b.group;
}
bool SameKey(const HeadsUpRequest& a, const std::u16string& app,
             const std::u16string& tag, const std::u16string& group) {
  return a.app_id == app && a.tag == tag && a.group == group;
}
struct Completion {
  Completion() : ready(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
  ~Completion() { if (ready) CloseHandle(ready); }
  HANDLE ready;
  LONG status = E_FAIL;
};
struct Command {
  enum Kind { Show, Remove, Clear } kind;
  HeadsUpRequest request;
  std::shared_ptr<Completion> completion;
};

std::unique_ptr<Gdiplus::GraphicsPath> Rounded(float x, float y, float w, float h, float r) {
  auto path = std::make_unique<Gdiplus::GraphicsPath>();
  float size = r * 2;
  path->AddArc(x, y, size, size, 180, 90);
  path->AddArc(x + w - size, y, size, size, 270, 90);
  path->AddArc(x + w - size, y + h - size, size, size, 0, 90);
  path->AddArc(x, y + h - size, size, size, 90, 90);
  path->CloseFigure();
  return path;
}
void String(Gdiplus::Graphics& g, const std::u16string& value,
            Gdiplus::Font& font, Gdiplus::Brush& brush, float x, float y,
            float w, float h, bool rtl = false) {
  if (value.empty() || w <= 0 || h <= 0) return;
  std::wstring text = WString(value);
  Gdiplus::StringFormat fmt;
  fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
  fmt.SetFormatFlags(rtl ? Gdiplus::StringFormatFlagsDirectionRightToLeft
                         : Gdiplus::StringFormatFlagsNoWrap);
  fmt.SetAlignment(rtl ? Gdiplus::StringAlignmentFar : Gdiplus::StringAlignmentNear);
  g.DrawString(text.c_str(), static_cast<INT>(text.size()), &font,
               Gdiplus::RectF(x, y, w, h), &fmt, &brush);
}

int ActionX(int index) {
  const int count = static_cast<int>(g_current ? g_current->actions.size() : 0);
  const int actionWidth = std::min(148, (g_width - 32) / std::max(1, count));
  return g_width - 16 - (count - index) * actionWidth;
}
RECT ActionRect(int index) {
  int x = ActionX(index);
  return {x, g_height - 51, x + std::min(139, (g_width - 32) / std::max(1, static_cast<int>(g_current->actions.size())) - 7), g_height - 13};
}

void Paint(HWND hwnd) {
  PAINTSTRUCT ps{};
  HDC dc = BeginPaint(hwnd, &ps);
  if (!dc) return;
  if (!g_current || !g_gdi_ready) { EndPaint(hwnd, &ps); return; }
  Gdiplus::Graphics g(dc);
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
  Gdiplus::SolidBrush surface(Gdiplus::Color(255, 249, 250, 255));
  Gdiplus::SolidBrush primary(Gdiplus::Color(255, 33, 43, 61));
  Gdiplus::SolidBrush secondary(Gdiplus::Color(255, 95, 107, 127));
  Gdiplus::SolidBrush accent(Gdiplus::Color(255, 55, 86, 145));
  Gdiplus::SolidBrush iconBg(Gdiplus::Color(255, 225, 234, 249));
  Gdiplus::Pen outline(Gdiplus::Color(255, 215, 223, 237), 1.0f);
  Gdiplus::FontFamily family(L"Segoe UI");
  Gdiplus::Font appFont(&family, 13, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
  Gdiplus::Font titleFont(&family, 16, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
  Gdiplus::Font bodyFont(&family, 14, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
  Gdiplus::Font actionFont(&family, 12, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
  auto shape = Rounded(1, 1, static_cast<float>(g_width - 3),
                       static_cast<float>(g_height - 3), 20);
  g.FillPath(&surface, shape.get());
  g.DrawPath(&outline, shape.get());

  const bool rtl = Rtl(g_current->app_label) || Rtl(g_current->title);
  int iconX = rtl ? g_width - 57 : 16;
  auto iconShape = Rounded(static_cast<float>(iconX), 15, 39, 39, 13);
  g.FillPath(&iconBg, iconShape.get());
  if (!g_current->icon_path.empty()) {
    Gdiplus::Image icon(W(g_current->icon_path));
    if (icon.GetLastStatus() == Gdiplus::Ok)
      g.DrawImage(&icon, Gdiplus::Rect(iconX + 4, 19, 31, 31));
  }

  const float textX = rtl ? 53.0f : 65.0f;
  const float textW = static_cast<float>(g_width - 116);
  String(g, g_current->app_label, appFont, accent, textX, 16, textW, 22, rtl);
  String(g, g_current->title, titleFont, primary, 20, 61,
         static_cast<float>(g_width - 40), 25, Rtl(g_current->title));
  String(g, g_current->text, bodyFont, secondary, 20, 91,
         static_cast<float>(g_width - 40),
         g_current->actions.empty() ? 42.0f : 34.0f, Rtl(g_current->text));

  Gdiplus::Pen closePen(Gdiplus::Color(255, 105, 115, 133), 1.7f);
  const int cx = rtl ? 19 : g_width - 33;
  g.DrawLine(&closePen, cx, 22, cx + 13, 35);
  g.DrawLine(&closePen, cx + 13, 22, cx, 35);
  if (!g_current->actions.empty()) {
    for (size_t i = 0; i < g_current->actions.size(); ++i) {
      RECT rect = ActionRect(static_cast<int>(i));
      auto chip = Rounded(static_cast<float>(rect.left),
                          static_cast<float>(rect.top),
                          static_cast<float>(rect.right - rect.left),
                          static_cast<float>(rect.bottom - rect.top), 16);
      Gdiplus::SolidBrush chipBg(Gdiplus::Color(255, 228, 236, 250));
      g.FillPath(&chipBg, chip.get());
      String(g, g_current->actions[i].label, actionFont, accent,
             static_cast<float>(rect.left + 7),
             static_cast<float>(rect.top + 8),
             static_cast<float>(rect.right - rect.left - 14),
             25.0f, Rtl(g_current->actions[i].label));
    }
  }
  EndPaint(hwnd, &ps);
}

bool PopupAllowed(const HeadsUpRequest& request) {
  QUERY_USER_NOTIFICATION_STATE state{};
  // The custom surface must respect host presentation/full-screen/lock state
  // as well as the same app/user/policy setting as the retained Windows toast.
  return SUCCEEDED(SHQueryUserNotificationState(&state)) &&
      state == QUNS_ACCEPTS_NOTIFICATIONS && gesher_toast_enabled(W(request.app_id));
}
long DisplayCurrent(bool restartTimer = true) {
  if (!g_current || !PopupAllowed(*g_current)) return S_FALSE;
  if (!g_popup) {
    g_popup = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        L"GesherAndroidHeadsUp", L"", WS_POPUP,
        0, 0, kWidth, 155, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_popup) return E_FAIL;
  }
  g_height = g_current->actions.empty() ? 145 : 187;
  HWND foreground = GetForegroundWindow();
  HMONITOR monitor = MonitorFromWindow(foreground, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(monitor, &mi)) {
    mi.rcWork = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
  }
  int workWidth = mi.rcWork.right - mi.rcWork.left;
  g_width = std::max(220, std::min(kWidth, workWidth - 32));
  const int x = mi.rcWork.right - g_width - kMargin;
  const int y = mi.rcWork.top + kMargin;
  HRGN clip = CreateRoundRectRgn(0, 0, g_width + 1, g_height + 1, 36, 36);
  if (clip && !SetWindowRgn(g_popup, clip, TRUE)) DeleteObject(clip);
  if (!SetWindowPos(g_popup, HWND_TOPMOST, x, y, g_width, g_height,
                   SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOOWNERZORDER)) return E_FAIL;
  InvalidateRect(g_popup, nullptr, TRUE);
  if (restartTimer && !SetTimer(g_popup, kExpire,
                               g_current->high_priority ? 7500 : 5500, nullptr)) return E_FAIL;
  return S_OK;
}
void Next() {
  if (g_popup) { KillTimer(g_popup, kExpire); ShowWindow(g_popup, SW_HIDE); }
  g_current.reset();
  while (!g_pending.empty()) {
    g_current.reset(new HeadsUpRequest(std::move(g_pending.front())));
    g_pending.pop_front();
    if (DisplayCurrent() == S_OK) return;
    if (g_popup) { KillTimer(g_popup, kExpire); ShowWindow(g_popup, SW_HIDE); }
    g_current.reset();
  }
}
void Activate(const std::u16string& arguments) {
  if (!g_current || arguments.empty()) return;
  gesher_toast_activated(W(g_current->app_id), W(g_current->tag),
                         W(g_current->group), W(arguments));
  Next();  // notification remains in Windows history; Android handles auto-cancel
}
LRESULT CALLBACK PopupProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
  switch (message) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: Paint(hwnd); return 0;
    case WM_TIMER:
      if (wparam == kExpire) { Next(); return 0; }
      break;
    case WM_SETTINGCHANGE:
      if (g_current && !PopupAllowed(*g_current)) Next();
      break;
    case WM_LBUTTONUP: {
      if (!g_current) return 0;
      const POINT at{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      const bool rtl = Rtl(g_current->app_label) || Rtl(g_current->title);
      RECT closeRect = rtl ? RECT{11, 11, 48, 50}
                           : RECT{g_width - 48, 11, g_width - 11, 50};
      if (PtInRect(&closeRect, at)) { Next(); return 0; }
      for (size_t i = 0; i < g_current->actions.size(); ++i) {
        RECT rect = ActionRect(static_cast<int>(i));
        if (PtInRect(&rect, at)) {
          std::u16string argument = g_current->actions[i].arguments;
          Activate(argument);
          return 0;
        }
      }
      std::u16string launch = g_current->launch_arguments;
      Activate(launch);
      return 0;
    }
    case WM_DESTROY: g_popup = nullptr; return 0;
  }
  return DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT CALLBACK DispatcherProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg != kCommand) return DefWindowProcW(hwnd, msg, wp, lp);
  std::unique_ptr<Command> command(reinterpret_cast<Command*>(lp));
  if (!command) return 0;
  LONG outcome = S_OK;
  if (command->kind == Command::Show) {
    if (!PopupAllowed(command->request)) {
      g_pending.erase(std::remove_if(g_pending.begin(), g_pending.end(),
          [&](const HeadsUpRequest& queued) { return Same(queued, command->request); }), g_pending.end());
      if (g_current && Same(*g_current, command->request)) Next();
    } else if (g_current && Same(*g_current, command->request)) {
      *g_current = command->request;
      outcome = DisplayCurrent(!command->request.update_only);
      if (outcome != S_OK) Next();
    } else {
      auto match = std::find_if(g_pending.begin(), g_pending.end(),
          [&](const HeadsUpRequest& queued) { return Same(queued, command->request); });
      if (match != g_pending.end()) *match = command->request;
      else if (command->request.update_only) { /* No existing alert to refresh. */ }
      else if (g_current) {
        if (g_pending.size() == kMaxQueued) g_pending.pop_front();
        g_pending.push_back(command->request);
      } else {
        g_current.reset(new HeadsUpRequest(command->request));
        outcome = DisplayCurrent();
        if (outcome != S_OK) Next();
      }
    }
  } else {
    const auto& id = command->request;
    g_pending.erase(std::remove_if(g_pending.begin(), g_pending.end(),
        [&](const HeadsUpRequest& queued) {
          return command->kind == Command::Clear ? queued.app_id == id.app_id
              : SameKey(queued, id.app_id, id.tag, id.group);
        }), g_pending.end());
    if (g_current && (command->kind == Command::Clear
        ? g_current->app_id == id.app_id
        : SameKey(*g_current, id.app_id, id.tag, id.group))) Next();
  }
  // A host policy suppression is successful quiet delivery to Action Center,
  // not a rendering error that should trigger another native banner.
  if (outcome == S_FALSE) outcome = S_OK;
  if (command->completion) {
    command->completion->status = outcome;
    if (command->completion->ready) SetEvent(command->completion->ready);
  }
  return 0;
}
DWORD WINAPI UiThread(void* raw) {
  HANDLE ready = static_cast<HANDLE>(raw);
  HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  Gdiplus::GdiplusStartupInput input;
  ULONG_PTR token = 0;
  g_gdi_ready = SUCCEEDED(apartment) &&
      Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
  WNDCLASSW popup{};
  popup.style = CS_DROPSHADOW;
  popup.hInstance = GetModuleHandleW(nullptr);
  popup.lpszClassName = L"GesherAndroidHeadsUp";
  popup.lpfnWndProc = PopupProc;
  WNDCLASSW dispatcher = popup;
  dispatcher.style = 0;
  dispatcher.lpszClassName = L"GesherAndroidHeadsUpDispatcher";
  dispatcher.lpfnWndProc = DispatcherProc;
  if (g_gdi_ready && RegisterClassW(&popup) && RegisterClassW(&dispatcher)) {
    g_dispatch.store(CreateWindowExW(0, dispatcher.lpszClassName, L"", 0, 0, 0,
                                    0, 0, HWND_MESSAGE, nullptr, popup.hInstance, nullptr));
  }
  SetEvent(ready);
  CloseHandle(ready);  // the UI thread owns the startup event after CreateThread
  MSG message{};
  while (g_dispatch.load() && GetMessageW(&message, nullptr, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  g_dispatch.store(nullptr);
  if (g_popup) DestroyWindow(g_popup);
  if (g_gdi_ready) Gdiplus::GdiplusShutdown(token);
  if (SUCCEEDED(apartment)) CoUninitialize();
  return 0;
}
HWND Dispatcher() {
  std::lock_guard<std::mutex> guard(g_start_lock);
  HWND existing = g_dispatch.load();
  if (existing && IsWindow(existing)) return existing;
  if (g_thread) return nullptr;  // failed start; do not spin/restart on every notification
  HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!ready) return nullptr;
  // Each side owns a distinct handle. The UI thread can signal after timeout,
  // but must never close the very handle another thread is waiting on.
  HANDLE signal = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), ready, GetCurrentProcess(), &signal,
                       EVENT_MODIFY_STATE, FALSE, 0)) {
    CloseHandle(ready);
    return nullptr;
  }
  g_thread = CreateThread(nullptr, 0, UiThread, signal, 0, nullptr);
  if (!g_thread) {
    CloseHandle(signal);
    CloseHandle(ready);
    return nullptr;
  }
  WaitForSingleObject(ready, 1800);
  CloseHandle(ready);
  return g_dispatch.load();
}
long Enqueue(Command* command, bool waitForDisplay) {
  HWND target = Dispatcher();
  if (!target) { delete command; return E_FAIL; }
  auto completion = waitForDisplay ? std::make_shared<Completion>() : nullptr;
  command->completion = completion;
  if (!PostMessageW(target, kCommand, 0, reinterpret_cast<LPARAM>(command))) {
    delete command;
    return HRESULT_FROM_WIN32(GetLastError());
  }
  if (!waitForDisplay || !completion || !completion->ready) return S_OK;
  DWORD status = WaitForSingleObject(completion->ready, 1800);
  // A queued notification may appear after a busy dispatcher wakes. Do not
  // post a duplicate Windows toast on a mere timeout.
  return status == WAIT_OBJECT_0 ? completion->status : S_OK;
}
}  // namespace

bool AndroidHeadsUpEnabled() {
  DWORD value = 0;
  DWORD size = sizeof(value);
  return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Gesher\\Notifications",
                      L"PopupStyle", RRF_RT_REG_DWORD, nullptr, &value, &size) ==
                          ERROR_SUCCESS && value == 1;
}
long ShowAndroidHeadsUp(const HeadsUpRequest& request) {
  if (request.app_id.empty() || request.launch_arguments.empty() ||
      request.launch_arguments.size() > 8192) return E_INVALIDARG;
  if (request.update_only && !g_dispatch.load()) return S_OK;
  Command* command = new Command{};
  command->kind = Command::Show;
  command->request = request;
  if (command->request.actions.size() > 2) command->request.actions.resize(2);
  // Presentation bounds, not logical notification payload bounds.
  if (command->request.app_label.size() > 240) command->request.app_label.resize(240);
  if (command->request.title.size() > 900) command->request.title.resize(900);
  if (command->request.text.size() > 2200) command->request.text.resize(2200);
  return Enqueue(command, true);
}
void DismissAndroidHeadsUp(const std::u16string& app, const std::u16string& tag,
                           const std::u16string& group) {
  if (!g_dispatch.load()) return;
  Command* command = new Command{};
  command->kind = Command::Remove;
  command->request.app_id = app;
  command->request.tag = tag;
  command->request.group = group;
  (void)Enqueue(command, false);
}
void ClearAndroidHeadsUps(const std::u16string& app) {
  if (!g_dispatch.load()) return;
  Command* command = new Command{};
  command->kind = Command::Clear;
  command->request.app_id = app;
  (void)Enqueue(command, false);
}
}  // namespace windows
}  // namespace gesher
