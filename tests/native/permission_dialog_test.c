/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
/* Exercises only synthetic dialogs on a private desktop that is never shown. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "../../compat/locale/ui_locale.h"
#include "../../compat/credentials/permission_dialog.inc"
#include "../../compat/credentials/background_permission_dialog.inc"
#include "../../compat/credentials/review_permission_dialog.inc"
#include "../../compat/credentials/exact_alarm_dialog.inc"

enum { DENY, ALLOW, CLOSE, ENTER, ESCAPE, TAB_ALLOW, CLOSE_BUTTON };
static int action;
static int checks;
static int failures;
static int phase;
static BOOL expect_icon;
static enum GesherUiLanguage language;
static WCHAR permissions[8193];
static int exact_action;
// Background dialog actions: its three buttons, then Enter, Escape and close.
enum { BG_ALWAYS, BG_FOREGROUND, BG_DENY, BG_ENTER, BG_ESCAPE, BG_CLOSE, BG_TAB_DENY };
static int background_action;
// Review dialog actions: confirm all, toggle one off then confirm, cancel, Enter, Escape, close.
enum { RV_CONFIRM_ALL, RV_TOGGLE_ONE, RV_TAB_SPACE_CONFIRM, RV_CANCEL, RV_ENTER, RV_ESCAPE, RV_CLOSE,
       RV_MANAGED_CONFIRM, RV_MANAGED_CANCEL };
static int review_action;
static int review_expected_count = 2;
static int review_phase = 0;
static unsigned char review_initial[REVIEW_MAX_GROUPS];
static unsigned char review_changeable[REVIEW_MAX_GROUPS];
static unsigned char exact_initial[] = {0, 1};
static BOOL prompt_confirmation;
static int prompt_action;
static const WCHAR* prompt_message = L"com.example.app\r\nandroid.permission.CAMERA";
static BOOL prompt_scrolls;
static BOOL prompt_truncated;
static UINT prompt_icon;
static WCHAR prompt_text[40002];
static WCHAR huge_message[40001];

static void Check(BOOL condition, const char* message) {
  ++checks;
  if (!condition) { ++failures; fprintf(stderr, "FAIL: %s\n", message); }
}

static BOOL SeparatedInReadingOrder(HWND first, HWND second, BOOL rtl) {
  RECT a, b;
  if (!GetWindowRect(first, &a) || !GetWindowRect(second, &b)) return FALSE;
  return rtl ? b.right <= a.left : a.right <= b.left;
}

static BOOL InsetAndSelectable(HWND dialog, HWND card, HWND edit) {
  RECT outer, inner;
  if (!GetWindowRect(card, &outer) || !GetWindowRect(edit, &inner)) return FALSE;
  POINT center = {(inner.left + inner.right) / 2, (inner.top + inner.bottom) / 2};
  return outer.left < inner.left && outer.top < inner.top &&
      inner.right < outer.right && inner.bottom < outer.bottom &&
      ScreenToClient(dialog, &center) && ChildWindowFromPoint(dialog, center) == edit;
}

static void CALLBACK Inspect(HWND dialog, UINT message, UINT_PTR timer, DWORD time) {
  (void)message; (void)time;
  KillTimer(dialog, timer);
  if (phase == 1) {
    Check(GetFocus() == GetDlgItem(dialog, IDYES), "Tab reaches Allow from default Deny");
    PostMessageW(GetFocus(), WM_KEYDOWN, VK_RETURN, 0);
    return;
  }
  HWND package = GetDlgItem(dialog, PERMISSION_PACKAGE);
  HWND details = GetDlgItem(dialog, PERMISSION_DETAILS);
  HWND deny = GetDlgItem(dialog, IDNO);
  HWND allow = GetDlgItem(dialog, IDYES);
  Check(package && details && deny && allow, "all interactive controls exist");
  /* Rounded host surface must not replace native and accessible permission
   * controls, or change the safe default. */
  HWND package_card = GetDlgItem(dialog, PERMISSION_PACKAGE_CARD);
  HWND details_card = GetDlgItem(dialog, PERMISSION_DETAILS_CARD);
  HWND close_button = GetDlgItem(dialog, IDCANCEL);
  Check(package_card != NULL && details_card != NULL,
      "permission form has both modern tonal containers");
  Check(close_button != NULL && (GetWindowLongW(close_button, GWL_STYLE) & BS_TYPEMASK) == BS_OWNERDRAW,
      "modern permission form has an explicit accessible close button");
  Check((GetWindowLongW(package_card, GWL_STYLE) & SS_TYPEMASK) == SS_OWNERDRAW
      && (GetWindowLongW(details_card, GWL_STYLE) & SS_TYPEMASK) == SS_OWNERDRAW,
      "permission surfaces are drawn by the shared host instead of legacy edit borders");
  const BOOL rtl_layout = GesherUiRtl(language) || GesherDesktopRtl();
  Check(SeparatedInReadingOrder(GetDlgItem(dialog, PERMISSION_BRAND), close_button, rtl_layout),
      "brand and close action never overlap in either reading direction");
  const DWORD frame = GetWindowLongW(dialog, GWL_STYLE) & (WS_CAPTION | WS_SYSMENU);
  Check(frame == (GesherHostHighContrast() ? (WS_CAPTION | WS_SYSMENU) : 0),
      "only high-contrast consent uses the Windows caption and system menu");

  Check(GetWindow(dialog, GW_OWNER) == NULL && (GetWindowLongW(dialog, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0,
      "unowned, non-tool window gets its own taskbar button");
  Check((SendMessageW(dialog, WM_GETICON, ICON_BIG, 0) != 0) == expect_icon,
      expect_icon ? "gesher.ico is the taskbar icon" : "no icon is set without gesher.ico (big)");
  Check((SendMessageW(dialog, WM_GETICON, ICON_SMALL, 0) != 0) == expect_icon,
      expect_icon ? "gesher.ico is the title-bar icon" : "no icon is set without gesher.ico (small)");
  Check((GetWindowLongW(deny, GWL_STYLE) & BS_TYPEMASK) == BS_OWNERDRAW,
      "Deny button uses the shared modern host presentation");
  Check((GetWindowLongW(allow, GWL_STYLE) & BS_TYPEMASK) == BS_OWNERDRAW,
      "Allow button uses the shared modern host presentation");
  Check(InsetAndSelectable(dialog, package_card, package),
      "package edit is inset and receives clicks above its card");
  Check(InsetAndSelectable(dialog, details_card, details),
      "permission details are inset and receive clicks above their card");
  if (GesherHostHighContrast()) {
    /* The single-line EDIT draws its system border inside its client area. */
    RECT package_text = {0};
    SendMessageW(package, EM_GETRECT, 0, (LPARAM)&package_text);
    Check(package_text.top >= GetSystemMetrics(SM_CYBORDER), "high-contrast package border");
  }
  Check(GetFocus() == deny, "initial focus is Deny");
  Check(LOWORD(SendMessageW(dialog, DM_GETDEFID, 0, 0)) == IDNO, "default action is Deny");
  Check((GetWindowLongW(package, GWL_EXSTYLE) & (WS_EX_RTLREADING | WS_EX_LAYOUTRTL)) == 0,
      "package identifier stays LTR in both locales");
  Check((GetWindowLongW(package, GWL_STYLE) & ES_READONLY) != 0, "package is read-only");
  Check((GetWindowLongW(details, GWL_EXSTYLE) & WS_EX_RTLREADING) ==
      (GesherUiRtl(language) ? WS_EX_RTLREADING : 0), "permission reading direction follows locale");
  Check((GetWindowLongW(details, GWL_STYLE) & (ES_READONLY | ES_MULTILINE | WS_VSCROLL)) ==
      (ES_READONLY | ES_MULTILINE | WS_VSCROLL), "permissions are read-only multiline with scrollbar");
  WCHAR value[8193];
  GetWindowTextW(close_button, value, 8193);
  Check(wcscmp(value, GesherUiText(language, "android_app_close")) == 0, "localized Close label");
  GetWindowTextW(package, value, 8193);
  Check(wcscmp(value, L"com.ideomobile.mercantile") == 0, "exact package identifier, no bidi isolates");
  GetWindowTextW(details, value, 8193);
  Check(wcscmp(value, permissions) == 0, "long permission text is preserved without truncation");
  GetWindowTextW(deny, value, 8193);
  Check(wcscmp(value, GesherUiText(language, "permission_deny")) == 0, "localized Deny label");
  GetWindowTextW(allow, value, 8193);
  Check(wcscmp(value, GesherUiText(language, "permission_allow")) == 0, "localized Allow label");
  SendMessageW(details, EM_LINESCROLL, 0, 60);
  Check(SendMessageW(details, EM_GETFIRSTVISIBLELINE, 0, 0) > 0, "long request scrolls vertically");
  RECT client, bounds;
  GetClientRect(dialog, &client);
  GetWindowRect(allow, &bounds);
  Check(SeparatedInReadingOrder(deny, allow, rtl_layout),
      "button positions follow the locale while Deny remains the default");
  Check((GetWindowLongW(dialog, GWL_EXSTYLE) & WS_EX_LAYOUTRTL) == 0,
      "caption direction does not mirror the dialog's client coordinates");
  MapWindowPoints(NULL, dialog, (POINT*)&bounds, 2);
  Check(bounds.right <= client.right && bounds.bottom <= client.bottom, "Allow fits inside dialog");
  if (action == DENY || action == ALLOW) {
    SendMessageW(GetDlgItem(dialog, action == ALLOW ? IDYES : IDNO), BM_CLICK, 0, 0);
  } else if (action == CLOSE_BUTTON && close_button) {
    SendMessageW(close_button, BM_CLICK, 0, 0);
  } else if (action == CLOSE || action == CLOSE_BUTTON) {
    PostMessageW(dialog, WM_CLOSE, 0, 0);
  } else if (action == TAB_ALLOW) {
    phase = 1;
    PostMessageW(GetFocus(), WM_KEYDOWN, VK_TAB, 0);
    SetTimer(dialog, 1, 20, Inspect);
  } else {
    PostMessageW(GetFocus(), WM_KEYDOWN, action == ESCAPE ? VK_ESCAPE : VK_RETURN, 0);
  }
}

static void CALLBACK InspectExactAlarm(HWND dialog, UINT message, UINT_PTR timer, DWORD time) {
  (void)message; (void)time;
  KillTimer(dialog, timer);
  HWND packages = GetDlgItem(dialog, EXACT_ALARM_PACKAGES);
  HWND allowed = GetDlgItem(dialog, EXACT_ALARM_ALLOWED);
  HWND apply = GetDlgItem(dialog, IDOK);
  HWND close = GetDlgItem(dialog, IDCANCEL);
  Check(packages && allowed && apply && close, "exact alarm Settings controls exist");
  Check(SeparatedInReadingOrder(close, apply, GesherUiRtl(language) || GesherDesktopRtl()),
      "exact alarm actions follow the desktop reading direction without overlap");
  Check(GetFocus() == close, "exact alarm Settings defaults to preserving current access");
  Check(LOWORD(SendMessageW(dialog, DM_GETDEFID, 0, 0)) == IDCANCEL, "closing Settings is default");
  Check(SendMessageW(allowed, BM_GETCHECK, 0, 0) == BST_UNCHECKED, "checkbox shows actual initial denial");
  Check((GetWindowLongW(packages, GWL_EXSTYLE) & (WS_EX_RTLREADING | WS_EX_LAYOUTRTL)) == 0,
      "exact alarm package identifiers remain LTR");
  if (exact_action == 0) { PostMessageW(dialog, WM_CLOSE, 0, 0); return; }
  if (exact_action == 1) {
    SendMessageW(allowed, BM_CLICK, 0, 0);
  } else {
    SendMessageW(packages, CB_SETCURSEL, 1, 0);
    SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(EXACT_ALARM_PACKAGES, CBN_SELCHANGE), (LPARAM)packages);
    Check(SendMessageW(allowed, BM_GETCHECK, 0, 0) == BST_CHECKED, "selection reads the selected app's current access");
    SendMessageW(allowed, BM_CLICK, 0, 0);
  }
  SendMessageW(apply, BM_CLICK, 0, 0);
}

/* The separate background-access choice (Android 16 BackgroundGrantBehavior). */
static void CALLBACK InspectBackground(HWND dialog, UINT message, UINT_PTR timer, DWORD time) {
  (void)message; (void)time;
  KillTimer(dialog, timer);
  HWND always = GetDlgItem(dialog, BACKGROUND_ALWAYS);
  HWND foreground = GetDlgItem(dialog, BACKGROUND_FOREGROUND);
  HWND deny = GetDlgItem(dialog, BACKGROUND_DENY);
  if (phase == 1) {
    // Android order: Allow all the time, Allow only while using the app (default), Don't allow.
    Check(GetFocus() == deny, "Tab from the default reaches Don't allow");
    PostMessageW(GetFocus(), WM_KEYDOWN, VK_RETURN, 0);
    return;
  }
  HWND package = GetDlgItem(dialog, BACKGROUND_PACKAGE);
  HWND details = GetDlgItem(dialog, BACKGROUND_DETAILS);
  Check(always && foreground && deny && package && details, "all background dialog controls exist");
  Check(GetWindow(dialog, GW_OWNER) == NULL && (GetWindowLongW(dialog, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0,
      "background dialog gets its own taskbar button");
  Check(GetFocus() == foreground, "background dialog focuses the choice that grants no background access");
  Check(LOWORD(SendMessageW(dialog, DM_GETDEFID, 0, 0)) == BACKGROUND_FOREGROUND,
      "background dialog default grants no background access");
  Check((GetWindowLongW(package, GWL_EXSTYLE) & (WS_EX_RTLREADING | WS_EX_LAYOUTRTL)) == 0,
      "background dialog package identifier stays LTR");
  Check((GetWindowLongW(details, GWL_STYLE) & (ES_READONLY | ES_MULTILINE)) == (ES_READONLY | ES_MULTILINE),
      "background permission text is read-only");
  WCHAR value[256];
  GetWindowTextW(always, value, 256);
  Check(wcscmp(value, GesherUiText(language, "background_permission_always")) == 0, "localized Allow all the time label");
  GetWindowTextW(foreground, value, 256);
  Check(wcscmp(value, GesherUiText(language, "background_permission_foreground")) == 0,
      "localized Allow only while using the app label");
  GetWindowTextW(deny, value, 256);
  Check(wcscmp(value, GesherUiText(language, "background_permission_deny")) == 0, "localized background Deny label");
  RECT client, bounds;
  GetClientRect(dialog, &client);
  GetWindowRect(deny, &bounds);
  MapWindowPoints(NULL, dialog, (POINT*)&bounds, 2);
  Check(bounds.right <= client.right && bounds.bottom <= client.bottom, "background choices fit inside the dialog");
  RECT first, second;
  GetWindowRect(always, &first);
  GetWindowRect(foreground, &second);
  GetWindowRect(deny, &bounds);
  Check(first.bottom <= second.top && second.bottom <= bounds.top,
      "background choices follow Android's order: all the time, while using, don't allow");
  Check(GetNextDlgTabItem(dialog, always, FALSE) == foreground && GetNextDlgTabItem(dialog, foreground, FALSE) == deny,
      "background choices tab in Android's order");
  if (background_action <= BG_DENY) {
    HWND button = background_action == BG_ALWAYS ? always : background_action == BG_FOREGROUND ? foreground : deny;
    SendMessageW(button, BM_CLICK, 0, 0);
  } else if (background_action == BG_CLOSE) {
    PostMessageW(dialog, WM_CLOSE, 0, 0);
  } else if (background_action == BG_TAB_DENY) {
    phase = 1;
    PostMessageW(GetFocus(), WM_KEYDOWN, VK_TAB, 0);
    SetTimer(dialog, 1, 20, InspectBackground);
  } else {
    PostMessageW(GetFocus(), WM_KEYDOWN, background_action == BG_ESCAPE ? VK_ESCAPE : VK_RETURN, 0);
  }
}

/* The same UI component handles the system-server's account-token consent and
 * the shell's error/crash messages. Verify those real paths, not a duplicate UI. */
static void CALLBACK InspectHostPrompt(HWND dialog, UINT message, UINT_PTR timer, DWORD time) {
  (void)message; (void)time;
  KillTimer(dialog, timer);
  if (phase == 1) {
    Check(GetFocus() == GetDlgItem(dialog, IDYES), "Tab from default Deny reaches host Allow");
    PostMessageW(GetFocus(), WM_KEYDOWN, VK_RETURN, 0);
    return;
  }
  HWND text = GetDlgItem(dialog, GESHER_HOST_MESSAGE_TEXT);
  HWND accept = GetDlgItem(dialog, prompt_confirmation ? IDYES : IDOK);
  HWND deny = GetDlgItem(dialog, IDCANCEL);
  Check(text != NULL && accept != NULL, "host prompt has readable text and an action");
  Check(GetWindow(dialog, GW_OWNER) == NULL && (GetWindowLongW(dialog, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0,
      "unowned host prompt gets its own taskbar button");
  Check((SendMessageW(dialog, WM_GETICON, ICON_BIG, 0) != 0) == expect_icon,
      expect_icon ? "gesher.ico is the host prompt's taskbar icon" : "no host prompt icon without gesher.ico (big)");
  Check((SendMessageW(dialog, WM_GETICON, ICON_SMALL, 0) != 0) == expect_icon,
      expect_icon ? "gesher.ico is the host prompt's title-bar icon" : "no host prompt icon without gesher.ico (small)");
  Check((deny != NULL) == prompt_confirmation, "only confirmations provide a deny action");
  if (prompt_confirmation) {
    Check(SeparatedInReadingOrder(deny, accept, GesherUiRtl(language)),
        "host prompt actions follow reading order without overlap");
  }
  Check(LOWORD(SendMessageW(dialog, DM_GETDEFID, 0, 0)) ==
      (prompt_confirmation ? IDCANCEL : IDOK), "prompt default is safe");
  Check(GetFocus() == (prompt_confirmation ? deny : accept),
      "initial prompt focus follows the safe default");
  Check((GetWindowLongW(accept, GWL_STYLE) & BS_TYPEMASK) == BS_OWNERDRAW,
      "host prompt uses the shared modern action");
  // The MessageBox icon kind shows the system icon, leading the text in reading order.
  HWND icon = GetDlgItem(dialog, GESHER_HOST_MESSAGE_ICON);
  if (prompt_icon != 0) {
    RECT icon_bounds = {0}, text_bounds = {0};
    HICON image = icon ? (HICON)SendMessageW(icon, STM_GETICON, 0, 0) : NULL;
    Check(icon != NULL && (GetWindowLongW(icon, GWL_STYLE) & SS_TYPEMASK) == SS_ICON
        && image != NULL, "host prompt shows its system icon");
    if (icon != NULL) {
      GetWindowRect(icon, &icon_bounds);
      GetWindowRect(text, &text_bounds);
      Check(GesherUiRtl(language) ? icon_bounds.left >= text_bounds.right
          : icon_bounds.right <= text_bounds.left,
          "host prompt icon leads the text in reading order");
    }
    // The icon is extracted at the window's DPI, not stretched from the system size.
    ICONINFO info = {0};
    BITMAP bitmap = {0};
    HDC screen = GetDC(NULL);
    int expected = MulDiv(32, GesherHostDpi(dialog, screen), 96);
    ReleaseDC(NULL, screen);
    if (image != NULL && GetIconInfo(image, &info)) {
      GetObjectW(info.hbmColor ? info.hbmColor : info.hbmMask, sizeof(bitmap), &bitmap);
      if (info.hbmColor) DeleteObject(info.hbmColor);
      if (info.hbmMask) DeleteObject(info.hbmMask);
    }
    Check(bitmap.bmWidth == expected, "host prompt icon matches the window DPI");
  } else {
    Check(icon == NULL, "host prompt without an icon kind shows none");
  }
  WCHAR klass[16] = {0};
  GetClassNameW(text, klass, 16);
  if (prompt_scrolls) {
    Check(lstrcmpiW(klass, L"Edit") == 0
        && (GetWindowLongW(text, GWL_STYLE) & (ES_READONLY | ES_MULTILINE | WS_VSCROLL))
        == (ES_READONLY | ES_MULTILINE | WS_VSCROLL), "long host message is scrollable and read-only");
  } else {
    // Short text is plain dialog text (announced with the dialog), never a mnemonic.
    Check(lstrcmpiW(klass, L"Static") == 0
        && (GetWindowLongW(text, GWL_STYLE) & SS_NOPREFIX) != 0,
        "short host message is static dialog text");
  }
  Check(((GetWindowLongW(dialog, GWL_EXSTYLE) & WS_EX_RTLREADING) != 0)
      == GesherUiRtl(language), "host prompt title reading direction follows locale");
  int length = GetWindowTextW(text, prompt_text, 40002);
  if (prompt_truncated) {
    Check(length == 32001 && wcsncmp(prompt_text, prompt_message, 32000) == 0
        && prompt_text[32000] == 0x2026, "oversized host message is shown truncated, not dropped");
  } else {
    Check(wcscmp(prompt_text, prompt_message) == 0, "host prompt preserves its multiline content");
  }
  if (prompt_action == ALLOW) {
    SendMessageW(accept, BM_CLICK, 0, 0);
  } else if (prompt_action == DENY) {
    SendMessageW(deny, BM_CLICK, 0, 0);
  } else if (prompt_action == CLOSE) {
    PostMessageW(dialog, WM_CLOSE, 0, 0);
  } else if (prompt_action == ESCAPE || prompt_action == ENTER) {
    PostMessageW(GetFocus(), WM_KEYDOWN, prompt_action == ESCAPE ? VK_ESCAPE : VK_RETURN, 0);
  } else if (prompt_action == TAB_ALLOW) {
    phase = 1;
    PostMessageW(GetFocus(), WM_KEYDOWN, VK_TAB, 0);
    SetTimer(dialog, 1, 20, InspectHostPrompt);
  }
}

static void CALLBACK InspectReview(HWND dialog, UINT message, UINT_PTR timer, DWORD time) {
  (void)message; (void)time;
  KillTimer(dialog, timer);
  HWND package = GetDlgItem(dialog, REVIEW_PACKAGE);
  HWND box0 = GetDlgItem(dialog, REVIEW_GROUP_BASE);
  HWND box_last = GetDlgItem(dialog, REVIEW_GROUP_BASE + review_expected_count - 1);
  HWND confirm = GetDlgItem(dialog, IDOK);
  HWND cancel = GetDlgItem(dialog, IDCANCEL);
  Check(package && box0 && box_last && confirm && cancel, "all review controls exist");
  if (review_phase == 0) {
    Check(GetFocus() == cancel, "review initial focus is Cancel");
    Check(LOWORD(SendMessageW(dialog, DM_GETDEFID, 0, 0)) == IDCANCEL, "review default action is Cancel");
    Check((GetWindowLongW(package, GWL_EXSTYLE) & (WS_EX_RTLREADING | WS_EX_LAYOUTRTL)) == 0,
        "review package identifier stays LTR in both locales");
    Check((GetWindowLongW(package, GWL_STYLE) & ES_READONLY) != 0, "review package is read-only");
    Check((GetWindowLongW(confirm, GWL_STYLE) & BS_TYPEMASK) == BS_OWNERDRAW,
        "review Confirm button uses shared host presentation");
    Check((GetWindowLongW(cancel, GWL_STYLE) & BS_TYPEMASK) == BS_OWNERDRAW,
        "review Cancel button uses shared host presentation");
    for (int i = 0; i < review_expected_count; ++i) {
      HWND box = GetDlgItem(dialog, REVIEW_GROUP_BASE + i);
      Check(SendMessageW(box, BM_GETCHECK, 0, 0) == (review_initial[i] ? BST_CHECKED : BST_UNCHECKED),
          "review checkbox shows its actual admitted permission state");
      Check(!!IsWindowEnabled(box) == !!review_changeable[i],
          "only adjustable permissions offer an enabled checkbox");
      Check(!!(GetWindowLongW(box, GWL_STYLE) & WS_TABSTOP) == !!review_changeable[i],
          "only adjustable permission rows participate in keyboard navigation");
      if (!review_changeable[i]) {
        WCHAR value[256] = {0};
        GetWindowTextW(box, value, 256);
        const WCHAR* managed = GesherUiText(language, review_initial[i]
            ? "review_permission_managed_allowed" : "review_permission_managed_denied");
        Check(wcsncmp(value, managed, wcslen(managed)) == 0 && value[wcslen(managed)] == L'\n',
            "managed row visibly explains its enforced state in the current locale");
      }
    }
    const BOOL rtl = GesherUiRtl(language) || GesherDesktopRtl();
    Check(((GetWindowLongW(box0, GWL_STYLE) & BS_RIGHTBUTTON) != 0) == rtl,
        "review checkbox alignment follows locale direction");
    WCHAR value[256] = {0};
    GetWindowTextW(confirm, value, 256);
    Check(wcscmp(value, GesherUiText(language, "review_permission_confirm")) == 0, "localized review Confirm");
    GetWindowTextW(cancel, value, 256);
    Check(wcscmp(value, GesherUiText(language, "review_permission_cancel")) == 0, "localized review Cancel");
    RECT client, bounds, confirm_bounds, work_area, dlg_rect;
    GetClientRect(dialog, &client);
    GetWindowRect(confirm, &confirm_bounds);
    bounds = confirm_bounds;
    MapWindowPoints(NULL, dialog, (POINT*)&bounds, 2);
    Check(bounds.right <= client.right && bounds.bottom <= client.bottom, "review Confirm fits inside dialog");
    GetWindowRect(cancel, &bounds);
    Check(rtl ? confirm_bounds.left < bounds.left : bounds.left < confirm_bounds.left,
        "review actions follow the desktop direction");
    MapWindowPoints(NULL, dialog, (POINT*)&bounds, 2);
    Check(bounds.right <= client.right && bounds.bottom <= client.bottom, "review Cancel fits inside dialog");
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0)) {
      GetWindowRect(dialog, &dlg_rect);
      Check(dlg_rect.bottom - dlg_rect.top <= work_area.bottom - work_area.top,
          "review dialog height fits inside work area");
    }
    if (review_action == RV_MANAGED_CONFIRM || review_action == RV_MANAGED_CANCEL) {
      HWND scroll = GetDlgItem(dialog, REVIEW_SCROLL);
      if (review_expected_count > REVIEW_VISIBLE_ROWS) {
        Check(scroll != NULL, "overflowing review creates a scrollbar");
      }
      if (scroll) {
        RECT scroll_bounds, row_bounds;
        GetWindowRect(scroll, &scroll_bounds);
        GetWindowRect(box0, &row_bounds);
        Check(rtl ? scroll_bounds.right < row_bounds.left : row_bounds.right < scroll_bounds.left,
            "review scrollbar leaves room at the appropriate edge");
        for (int i = 0; i < review_expected_count; ++i)
          SendMessageW(dialog, WM_VSCROLL, SB_PAGEDOWN, (LPARAM)scroll);
        Check(IsWindowVisible(box_last), "scrolling exposes the final managed permission row");
        Check(!IsWindowVisible(box0), "scrolled-off managed review rows do not overlap visible rows");
        for (int i = 0; i < review_expected_count; ++i)
          SendMessageW(dialog, WM_VSCROLL, SB_PAGEUP, (LPARAM)scroll);
      } else {
        Check(GetNextDlgTabItem(dialog, box0, FALSE) == cancel,
            "keyboard navigation skips the immutable rows");
      }
      SendMessageW(box0, BM_CLICK, 0, 0);
      // Programmatic changes can bypass a control's disabled visual state.
      // The real dialog must still preserve every enforced policy decision.
      for (int i = 0; i < review_expected_count; ++i) {
        if (!review_changeable[i]) {
          SendDlgItemMessageW(dialog, REVIEW_GROUP_BASE + i, BM_SETCHECK,
              review_initial[i] ? BST_UNCHECKED : BST_CHECKED, 0);
        }
      }
      SendMessageW(review_action == RV_MANAGED_CONFIRM ? confirm : cancel, BM_CLICK, 0, 0);
    } else if (review_action == RV_CONFIRM_ALL) {
      SendMessageW(confirm, BM_CLICK, 0, 0);
    } else if (review_action == RV_TOGGLE_ONE) {
      SendMessageW(box0, BM_CLICK, 0, 0);
      SendMessageW(confirm, BM_CLICK, 0, 0);
    } else if (review_action == RV_TAB_SPACE_CONFIRM) {
      review_phase = 1;
      SetFocus(box0);
      PostMessageW(box0, WM_KEYDOWN, VK_SPACE, 0);
      PostMessageW(box0, WM_KEYUP, VK_SPACE, 0);
      SetTimer(dialog, 1, 20, InspectReview);
    } else if (review_action == RV_CANCEL) {
      SendMessageW(cancel, BM_CLICK, 0, 0);
    } else if (review_action == RV_CLOSE) {
      PostMessageW(dialog, WM_CLOSE, 0, 0);
    } else {
      PostMessageW(GetFocus(), WM_KEYDOWN, review_action == RV_ESCAPE ? VK_ESCAPE : VK_RETURN, 0);
    }
  } else {
    SendMessageW(confirm, BM_CLICK, 0, 0);
  }
}

static int ShowReview(const WCHAR* package_name, const WCHAR* const* groups,
        unsigned char* enabled, const unsigned char* changeable, int count) {
  review_expected_count = count;
  review_phase = 0;
  memcpy(review_initial, enabled, (size_t)count);
  memcpy(review_changeable, changeable, (size_t)count);
  return ReviewPermissionDialog(language, package_name, groups, enabled, changeable, count);
}

static LRESULT CALLBACK AfterInit(int code, WPARAM wparam, LPARAM lparam) {
  if (code >= 0) {
    CWPRETSTRUCT* call = (CWPRETSTRUCT*)lparam;
    if (call->message == WM_INITDIALOG) {
      if (GetDlgItem(call->hwnd, PERMISSION_DETAILS)) SetTimer(call->hwnd, 1, 20, Inspect);
      else if (GetDlgItem(call->hwnd, BACKGROUND_DETAILS)) SetTimer(call->hwnd, 1, 20, InspectBackground);
      else if (GetDlgItem(call->hwnd, REVIEW_PACKAGE)) SetTimer(call->hwnd, 1, 20, InspectReview);
      else if (GetDlgItem(call->hwnd, GESHER_HOST_MESSAGE_TEXT))
        SetTimer(call->hwnd, 1, 20, InspectHostPrompt);
    }
    if (call->message == WM_INITDIALOG && GetDlgItem(call->hwnd, EXACT_ALARM_PACKAGES)) {
      SetTimer(call->hwnd, 1, 20, InspectExactAlarm);
    }
  }
  return CallNextHookEx(NULL, code, wparam, lparam);
}

static DWORD WINAPI Watchdog(void* completed) {
  if (WaitForSingleObject((HANDLE)completed, 120000) != WAIT_OBJECT_0) {
    fprintf(stderr, "FAIL: permission dialog test exceeded 120 seconds\n");
    TerminateProcess(GetCurrentProcess(), 4);
  }
  return 0;
}

// The synthetic fixture: a 16x16 32-bit .ico (directory, entry, DIB header
// with doubled height, pixels, then an all-opaque AND mask).
enum { FIXTURE_ICON_BYTES = 6 + 16 + 40 + 16 * 16 * 4 + 16 * 4 };

static void FixtureIcon(BYTE* data) {
  memset(data, 0, FIXTURE_ICON_BYTES);
  const DWORD image = FIXTURE_ICON_BYTES - 22;
  BYTE header[22] = {0, 0, 1, 0, 1, 0, 16, 16, 0, 0, 1, 0, 32, 0,
      (BYTE)image, (BYTE)(image >> 8), 0, 0, 22, 0, 0, 0};
  memcpy(data, header, sizeof(header));
  BITMAPINFOHEADER info = {sizeof(info), 16, 32, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
  memcpy(data + 22, &info, sizeof(info));
  for (int i = 0; i < 16 * 16; ++i) {
    BYTE* pixel = data + 62 + i * 4;
    pixel[0] = 0xd0; pixel[1] = 0x70; pixel[2] = 0x20; pixel[3] = 0xff;
  }
}

// gesher.ico next to this executable, where the dialog looks for it (beside
// the module holding its code).
static BOOL IconPath(WCHAR* path) {
  DWORD length = GetModuleFileNameW(NULL, path, MAX_PATH);
  if (length == 0 || length >= MAX_PATH) return FALSE;
  WCHAR* name = path;
  for (WCHAR* at = path; *at; ++at) if (*at == L'\\' || *at == L'/') name = at + 1;
  wcscpy(name, L"gesher.ico");
  return TRUE;
}

// A fixture left by a run that was killed mid-way is removed, so the run
// without gesher.ico still happens. Any other gesher.ico is left alone.
static void RemoveStaleFixture(const WCHAR* path) {
  HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (file == INVALID_HANDLE_VALUE) return;
  BYTE expected[FIXTURE_ICON_BYTES], actual[FIXTURE_ICON_BYTES + 1];
  FixtureIcon(expected);
  DWORD read = 0;
  BOOL same = ReadFile(file, actual, sizeof(actual), &read, NULL) && read == FIXTURE_ICON_BYTES
      && memcmp(expected, actual, FIXTURE_ICON_BYTES) == 0;
  CloseHandle(file);
  if (same) DeleteFileW(path);
}

// Writes the fixture; false if a gesher.ico already exists there.
static BOOL WriteFixtureIcon(const WCHAR* path) {
  BYTE data[FIXTURE_ICON_BYTES];
  FixtureIcon(data);
  HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (file == INVALID_HANDLE_VALUE) return FALSE;
  DWORD written = 0;
  BOOL ok = WriteFile(file, data, sizeof(data), &written, NULL) && written == sizeof(data);
  CloseHandle(file);
  if (!ok) DeleteFileW(path);
  return ok;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  HANDLE completed = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!completed) return 2;
  HANDLE watchdog = CreateThread(NULL, 0, Watchdog, completed, 0, NULL);
  if (!watchdog) { CloseHandle(completed); return 2; }
  WCHAR name[80];
  swprintf(name, 80, L"gesher-permission-qa-%lu", GetCurrentProcessId());
  HDESK original = GetThreadDesktop(GetCurrentThreadId());
  HDESK desktop = CreateDesktopW(name, NULL, NULL, 0, GENERIC_ALL, NULL);
  if (!desktop || !SetThreadDesktop(desktop)) return 2;
  HHOOK hook = SetWindowsHookExW(WH_CALLWNDPROCRET, AfterInit, NULL, GetCurrentThreadId());
  if (!hook) return 3;
  WCHAR icon_path[MAX_PATH + 16];
  BOOL have_path = IconPath(icon_path);
  Check(have_path, "test executable path resolves");
  if (have_path) RemoveStaleFixture(icon_path);
  BOOL fixture_icon = FALSE;
  for (int locale = 0; locale < 2; ++locale) {
    language = locale ? GESHER_UI_HE : GESHER_UI_EN;
    SetEnvironmentVariableW(L"GESHER_LOCALES", locale ? L"he-IL" : L"en-US");
    // English runs without gesher.ico (the dialog still works), Hebrew with it.
    if (locale == 0) {
      expect_icon = have_path && GetFileAttributesW(icon_path) != INVALID_FILE_ATTRIBUTES;
    } else if (have_path && !expect_icon) {
      fixture_icon = WriteFixtureIcon(icon_path);
      Check(fixture_icon, "synthetic gesher.ico written next to the test");
      expect_icon = fixture_icon;
    }
    permissions[0] = 0;
    for (int row = 0; row < 90; ++row) {
      wcscat(permissions, locale
          ? L"\u05e6\u05d9\u05dc\u05d5\u05dd \u05ea\u05de\u05d5\u05e0\u05d5\u05ea \u202a(android.permission.CAMERA)\u202c\r\n"
          : L"Take photos \u202a(android.permission.CAMERA)\u202c\r\n");
    }
    for (action = DENY; action <= CLOSE_BUTTON; ++action) {
      phase = 0;
      int decision = PermissionDialog(language, L"com.ideomobile.mercantile", permissions);
      int expected = action == ALLOW || action == TAB_ALLOW ? PERMISSION_ALLOWED
          : action == DENY || action == ENTER ? PERMISSION_DENIED : PERMISSION_DISMISSED;
      Check(decision == expected, "only explicit buttons record a permission decision");
      printf("scenario: locale=%s action=%d result=%d\n", locale ? "he" : "en", action, decision);
    }
    for (background_action = BG_ALWAYS; background_action <= BG_TAB_DENY; ++background_action) {
      phase = 0;
      int choice = BackgroundPermissionDialog(language, L"com.google.android.gms",
          L"access location in the background \u202a(android.permission.ACCESS_BACKGROUND_LOCATION)\u202c");
      int expected = background_action == BG_ALWAYS ? BACKGROUND_ALWAYS_ALLOWED
          : background_action == BG_FOREGROUND || background_action == BG_ENTER ? BACKGROUND_FOREGROUND_ONLY
          : background_action == BG_DENY || background_action == BG_TAB_DENY ? BACKGROUND_DENIED
          : BACKGROUND_DISMISSED;
      Check(choice == expected, "only explicit background choices record a decision");
      printf("background scenario: locale=%s action=%d result=%d\n", locale ? "he" : "en", background_action, choice);
    }
    const WCHAR* review_groups[] = {
        L"Location \u202a(android.permission-group.LOCATION)\u202c",
        L"Camera \u202a(android.permission-group.CAMERA)\u202c"
    };
    const unsigned char review_mutable[] = {1, 1};
    for (review_action = RV_CONFIRM_ALL; review_action <= RV_CLOSE; ++review_action) {
      unsigned char enabled[2] = {1, 1};
      int decision = ShowReview(L"com.example.legacy", review_groups, enabled, review_mutable, 2);
      int expected = (review_action == RV_CONFIRM_ALL || review_action == RV_TOGGLE_ONE
          || review_action == RV_TAB_SPACE_CONFIRM)
          ? REVIEW_ALLOWED : REVIEW_DISMISSED;
      Check(decision == expected, "review dialog returns allowed only on explicit confirm");
      if (review_action == RV_TOGGLE_ONE || review_action == RV_TAB_SPACE_CONFIRM) {
        Check(enabled[0] == 0 && enabled[1] == 1, "toggled review group is recorded off");
      } else {
        Check(enabled[0] == 1 && enabled[1] == 1, "unconfirmed or untoggled review groups retain initial values");
      }
      printf("review scenario: locale=%s action=%d result=%d\n", locale ? "he" : "en", review_action, decision);
    }
    const WCHAR* managed_groups[] = {
        L"Location (adjustable permissions)",
        L"Camera \u202a(android.permission.CAMERA)\u202c",
        L"Microphone \u202a(android.permission.RECORD_AUDIO)\u202c"
    };
    const unsigned char managed_changeable[] = {1, 0, 0};
    for (review_action = RV_MANAGED_CONFIRM; review_action <= RV_MANAGED_CANCEL; ++review_action) {
      unsigned char enabled[] = {1, 1, 0};
      int decision = ShowReview(L"com.example.managed", managed_groups, enabled, managed_changeable, 3);
      Check(decision == (review_action == RV_MANAGED_CONFIRM ? REVIEW_ALLOWED : REVIEW_DISMISSED),
          "managed review still requires an explicit continue action");
      Check(enabled[0] == (review_action == RV_MANAGED_CONFIRM ? 0 : 1),
          "only confirmed adjustable choice is committed");
      Check(enabled[1] == 1 && enabled[2] == 0,
          "enforced grant and denial survive programmatic checkbox changes");
    }
    if (locale != 0) {
      const WCHAR* groups[REVIEW_VISIBLE_ROWS + 1];
      unsigned char enabled[REVIEW_VISIBLE_ROWS + 1];
      unsigned char changeable[REVIEW_VISIBLE_ROWS + 1];
      for (int i = 0; i <= REVIEW_VISIBLE_ROWS; ++i) {
        groups[i] = L"Permission group label";
        enabled[i] = 1;
        changeable[i] = i == 0 ? 1 : 0;
      }
      review_action = RV_MANAGED_CANCEL;
      Check(ShowReview(L"com.example.review.rtl", groups, enabled, changeable,
          REVIEW_VISIBLE_ROWS + 1) == REVIEW_DISMISSED, "RTL managed review scrolls and cancels");
    }
    if (locale == 0) {
      unsigned char single[1] = {1};
      review_action = RV_CONFIRM_ALL;
      Check(ShowReview(L"com.example.single", review_groups, single, review_mutable, 1) == REVIEW_ALLOWED
          && single[0] == 1, "single-group review succeeds");
      const WCHAR* many_groups[REVIEW_MAX_GROUPS];
      unsigned char many_enabled[REVIEW_MAX_GROUPS];
      unsigned char many_changeable[REVIEW_MAX_GROUPS];
      for (int i = 0; i < REVIEW_MAX_GROUPS; ++i) {
        many_groups[i] = L"Permission group label";
        many_enabled[i] = 1;
        many_changeable[i] = 1;
      }
      review_action = RV_CONFIRM_ALL;
      Check(ShowReview(L"com.example.many", many_groups, many_enabled, many_changeable,
          REVIEW_MAX_GROUPS) == REVIEW_ALLOWED, "max-groups scrollable review succeeds within work area");
      for (int i = 0; i < REVIEW_MAX_GROUPS; ++i) {
        many_enabled[i] = i == 0 || (i % 2) != 0;
        many_changeable[i] = i == 0;
      }
      review_action = RV_MANAGED_CONFIRM;
      Check(ShowReview(L"com.example.many.managed", many_groups, many_enabled, many_changeable,
          REVIEW_MAX_GROUPS) == REVIEW_ALLOWED, "max managed rows scroll within the work area");
      Check(many_enabled[0] == 0, "first adjustable row is still editable after scrolling");
      for (int i = 1; i < REVIEW_MAX_GROUPS; ++i) {
        Check(many_enabled[i] == (i % 2 != 0), "scrolling never makes a managed value adjustable");
      }
      Check(ReviewPermissionDialog(language, NULL, review_groups, single, review_mutable, 1) == REVIEW_UNAVAILABLE,
          "null package returns unavailable");
      Check(ReviewPermissionDialog(language, L"com.example.empty", review_groups, single, review_mutable, 0) == REVIEW_UNAVAILABLE,
          "zero groups returns unavailable");
      Check(ReviewPermissionDialog(language, L"com.example.overflow", many_groups, many_enabled, many_changeable,
          REVIEW_MAX_GROUPS + 1) == REVIEW_UNAVAILABLE, "over-limit groups returns unavailable");
      Check(ReviewPermissionDialog(language, L"com.example.no.policy", review_groups, single, NULL, 1)
          == REVIEW_UNAVAILABLE, "missing changeability snapshot returns unavailable");
      const WCHAR* missing_group[] = {NULL};
      Check(ReviewPermissionDialog(language, L"com.example.no.label", missing_group, single, review_mutable, 1)
          == REVIEW_UNAVAILABLE, "missing permission label returns unavailable");
    }
    const WCHAR* packages[] = {L"com.gesher.test.clock", L"com.gesher.test.reminder"};
    for (exact_action = 0; exact_action < 3; ++exact_action) {
      int result = ExactAlarmDialog(language, packages, exact_initial, 2);
      Check(result == (exact_action == 0 ? -1 : exact_action == 1 ? 1 : 2),
          "Settings returns only the explicitly applied selected-app choice");
      printf("exact alarm settings: locale=%s action=%d result=%d\n", locale ? "he" : "en", exact_action, result);
    }
  }
  /* An untranslated RTL locale mirrors the host layout even with English text. */
  SetEnvironmentVariableW(L"GESHER_LOCALES", L"ar-SA,en-US");
  language = GESHER_UI_EN;
  Check(GesherDesktopRtl(), "Arabic primary language requests RTL desktop chrome");
  phase = 0;
  action = ENTER;
  Check(PermissionDialog(language, L"com.ideomobile.mercantile", permissions) == PERMISSION_DENIED,
      "default remains Deny for Arabic desktop layout");
  SetEnvironmentVariableW(L"GESHER_LOCALES", NULL);
  // The host prompts below share the icon helper; they run with gesher.ico.
  // Account token consent is always default-No; Enter, Escape and close deny.
  for (int locale = 0; locale < 2; ++locale) {
    language = locale ? GESHER_UI_HE : GESHER_UI_EN;
    prompt_confirmation = TRUE;
    prompt_icon = MB_ICONQUESTION;
    for (prompt_action = DENY; prompt_action <= TAB_ALLOW; ++prompt_action) {
      phase = 0;
      BOOL accepted = GesherHostPrompt(GesherUiText(language, "account_title"),
          L"com.example.app\r\nandroid.permission.CAMERA",
          GesherUiText(language, "permission_allow"),
          GesherUiText(language, "permission_deny"),
          GesherUiRtl(language), NULL, prompt_icon);
      Check(accepted == (prompt_action == ALLOW || prompt_action == TAB_ALLOW),
          "only an explicit account-token Allow grants access");
    }
    // Launcher notices are informational: OK closes them, and X cancels safely.
    prompt_confirmation = FALSE;
    prompt_icon = MB_ICONERROR;
    for (prompt_action = ALLOW; prompt_action <= CLOSE; ++prompt_action) {
      phase = 0;
      BOOL accepted = GesherHostPrompt(GesherUiText(language, "brand"),
          L"com.example.app\r\nandroid.permission.CAMERA",
          GesherUiText(language, "cp_dialog_ok"), NULL,
          GesherUiRtl(language), NULL, prompt_icon);
      Check(accepted == (prompt_action == ALLOW), "information popup exits safely");
    }
  }
  // A long launch failure scrolls; one beyond the EDIT limit is still presented.
  prompt_confirmation = FALSE;
  prompt_action = ALLOW;
  phase = 0;
  prompt_scrolls = TRUE;
  prompt_message = permissions;
  prompt_icon = 0;
  Check(GesherHostPrompt(GesherUiText(language, "brand"), prompt_message,
      GesherUiText(language, "cp_dialog_ok"), NULL, GesherUiRtl(language), NULL, prompt_icon),
      "long information popup is presented");
  for (int i = 0; i < 40000; ++i) huge_message[i] = (i % 8 == 7) ? L' ' : L'a' + (i % 7);
  huge_message[40000] = 0;
  prompt_message = huge_message;
  prompt_truncated = TRUE;
  prompt_icon = MB_ICONERROR;
  Check(GesherHostPrompt(GesherUiText(language, "brand"), prompt_message,
      GesherUiText(language, "cp_dialog_ok"), NULL, GesherUiRtl(language), NULL, prompt_icon),
      "oversized information popup is presented");
  // A short message without an icon kind keeps the full-width static text.
  prompt_message = L"com.example.app\r\nandroid.permission.CAMERA";
  prompt_scrolls = FALSE;
  prompt_truncated = FALSE;
  prompt_icon = 0;
  Check(GesherHostPrompt(GesherUiText(language, "brand"), prompt_message,
      GesherUiText(language, "cp_dialog_ok"), NULL, GesherUiRtl(language), NULL, prompt_icon),
      "short information popup without an icon is presented");
  if (fixture_icon) DeleteFileW(icon_path);
  UnhookWindowsHookEx(hook);
  SetThreadDesktop(original);
  CloseDesktop(desktop);
  SetEvent(completed);
  WaitForSingleObject(watchdog, 1000);
  CloseHandle(watchdog);
  CloseHandle(completed);
  printf("permission_dialog_test: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
