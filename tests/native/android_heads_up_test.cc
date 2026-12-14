// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Production renderer and dispatcher on a never-displayed private desktop.
// Host notification-policy and activation boundaries are explicit stand-ins;
// real HWNDs, GDI+, timers, queue mutations and cancellation are exercised.
// This does not claim ART/JNI or the background-thread startup path coverage.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <cstdio>
#include <string>

static QUERY_USER_NOTIFICATION_STATE host_state = QUNS_ACCEPTS_NOTIFICATIONS;
static HRESULT host_query = S_OK;
static bool app_enabled = true, fail_timer = false;
static int timer_starts, checks, failures;
static std::wstring activated;
static HRESULT WINAPI FixtureNotificationState(QUERY_USER_NOTIFICATION_STATE* state) {
  *state = host_state;
  return host_query;
}
static UINT_PTR WINAPI FixtureSetTimer(HWND hwnd, UINT_PTR id, UINT interval, TIMERPROC proc) {
  ++timer_starts;
  return fail_timer ? 0 : ::SetTimer(hwnd, id, interval, proc);
}
#define SHQueryUserNotificationState FixtureNotificationState
#define SetTimer FixtureSetTimer
#include "../../compat/windows/android_heads_up.cc"
#undef SetTimer
#undef SHQueryUserNotificationState

extern "C" int gesher_toast_enabled(const wchar_t*) { return app_enabled; }
extern "C" void gesher_toast_activated(const wchar_t*, const wchar_t*, const wchar_t*,
                                       const wchar_t* arguments) { activated = arguments; }

using namespace gesher::windows;
static void Check(bool ok, const char* why) {
  ++checks;
  if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", why); }
}
static HeadsUpRequest Request(const char16_t* tag, bool quiet = false) {
  HeadsUpRequest result;
  result.app_id = u"Gesher.App.fixture";
  result.tag = tag;
  result.group = u"android";
  result.app_label = u"Fixture";
  result.title = u"Original title";
  result.text = u"Original body";
  result.launch_arguments = u"n|fixture";
  result.actions.push_back({u"Original action", u"a|0|old"});
  result.update_only = quiet;
  return result;
}
static LONG Apply(Command::Kind kind, const HeadsUpRequest& request) {
  auto completion = std::make_shared<Completion>();
  auto command = new Command{kind, request, completion};
  DispatcherProc(nullptr, kCommand, 0, reinterpret_cast<LPARAM>(command));
  Check(WaitForSingleObject(completion->ready, 0) == WAIT_OBJECT_0,
        "dispatcher signals completion");
  return completion->status;
}
static void Reset() {
  g_pending.clear();
  Next();
  host_query = S_OK;
  host_state = QUNS_ACCEPTS_NOTIFICATIONS;
  app_enabled = true;
  fail_timer = false;
  timer_starts = 0;
}
int main() {
  HDESK original = GetThreadDesktop(GetCurrentThreadId());
  wchar_t name[64];
  swprintf(name, 64, L"GesherHeadsUpTest-%lu", GetCurrentProcessId());
  HDESK desktop = CreateDesktopW(name, nullptr, nullptr, 0, GENERIC_ALL, nullptr);
  if (!desktop || !SetThreadDesktop(desktop)) return 2;
  HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  Gdiplus::GdiplusStartupInput input;
  ULONG_PTR token = 0;
  if (FAILED(apartment) || Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) return 2;
  g_gdi_ready = true;
  WNDCLASSW window{};
  window.hInstance = GetModuleHandleW(nullptr);
  window.lpszClassName = L"GesherAndroidHeadsUp";
  window.lpfnWndProc = PopupProc;
  if (!RegisterClassW(&window)) return 2;

  Check(ShowAndroidHeadsUp(Request(u"quiet", true)) == S_OK && !g_thread,
        "a quiet notification does not start an unused renderer thread");
  Apply(Command::Show, Request(u"quiet", true));
  Check(!g_current && g_pending.empty() && timer_starts == 0, "quiet delivery creates no popup");
  auto first = Request(u"one");
  Check(Apply(Command::Show, first) == S_OK && g_current && g_popup && IsWindowVisible(g_popup),
        "alert creates a real visible popup on the private desktop");
  Check((GetWindowLongPtrW(g_popup, GWL_EXSTYLE) & WS_EX_NOACTIVATE) != 0, "popup cannot take focus");
  auto update = first;
  update.update_only = true;
  update.title = u"Updated title";
  update.actions = {{u"Updated action", u"a|1|current"}};
  Apply(Command::Show, update);
  Check(g_current && g_current->title == update.title && timer_starts == 1,
        "quiet update replaces content without restarting its lifetime");
  if (g_current && g_popup) {
    UpdateWindow(g_popup);
    RECT action = ActionRect(0);
    SendMessageW(g_popup, WM_LBUTTONUP, 0, MAKELPARAM((action.left+action.right)/2,
                                                   (action.top+action.bottom)/2));
  }
  Check(activated == L"a|1|current" && !g_current, "action activates the latest notification payload");

  Reset();
  Apply(Command::Show, first);
  auto queued = Request(u"two");
  Apply(Command::Show, queued);
  queued.update_only = true;
  queued.text = u"Latest queued content";
  Apply(Command::Show, queued);
  Apply(Command::Show, Request(u"quiet-new", true));
  Check(g_pending.size() == 1 && timer_starts == 1, "quiet update neither duplicates nor appends an alert");
  SendMessageW(g_popup, WM_TIMER, kExpire, 0);
  Check(g_current && g_current->tag == queued.tag && g_current->text == queued.text && timer_starts == 2,
        "pending alert displays its updated content after the current alert expires");
  Apply(Command::Remove, queued);
  Check(!g_current && !IsWindowVisible(g_popup), "cancel hides the current popup");

  Reset();
  Apply(Command::Show, first);
  for (int i = 0; i < 12; ++i) {
    auto item = Request(u"queued");
    item.tag += static_cast<char16_t>(u'A' + i);
    Apply(Command::Show, item);
  }
  Check(g_pending.size() == 8, "pending alerts are bounded");
  auto other = Request(u"other");
  other.app_id = u"Gesher.App.other";
  Apply(Command::Show, other);
  Apply(Command::Clear, first);
  Check(g_current && g_current->app_id == other.app_id && g_pending.empty(),
        "clear removes one app's current and queued alerts without clearing another app");

  for (auto state : {QUNS_NOT_PRESENT, QUNS_BUSY, QUNS_RUNNING_D3D_FULL_SCREEN,
                     QUNS_PRESENTATION_MODE, QUNS_QUIET_TIME, QUNS_APP}) {
    Reset();
    host_state = state;
    Check(Apply(Command::Show, first) == S_OK && !g_current && g_pending.empty(),
          "host suppression is quiet success, never a fallback alert");
  }
  Reset(); host_query = E_FAIL;
  Check(Apply(Command::Show, first) == S_OK && !g_current, "host query failure remains quiet");
  Reset(); app_enabled = false;
  Check(Apply(Command::Show, first) == S_OK && !g_current, "disabled app cannot bypass Windows settings");
  Reset();
  Apply(Command::Show, first); Apply(Command::Show, Request(u"pending"));
  host_state = QUNS_PRESENTATION_MODE;
  SendMessageW(g_popup, WM_SETTINGCHANGE, 0, 0);
  Check(!g_current && g_pending.empty() && !IsWindowVisible(g_popup),
        "host policy changes remove visible alerts and are rechecked for queued alerts");
  Reset(); fail_timer = true;
  Check(FAILED(Apply(Command::Show, first)) && !g_current && !IsWindowVisible(g_popup),
        "failed lifetime timer cannot leave an immortal popup or claim successful rendering");

  Reset();
  if (g_popup) DestroyWindow(g_popup);
  UnregisterClassW(window.lpszClassName, window.hInstance);
  Gdiplus::GdiplusShutdown(token);
  CoUninitialize();
  SetThreadDesktop(original);
  CloseDesktop(desktop);
  std::printf("android_heads_up_test: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
