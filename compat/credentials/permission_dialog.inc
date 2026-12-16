/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
/* Included by account_crypto.c. Uses ordinary accessible Windows controls. */
#include "../windows/host_dialog_theme.h"

enum { PERMISSION_PACKAGE = 1101, PERMISSION_DETAILS = 1102, PERMISSION_BRAND = 1103,
       PERMISSION_HEADING = 1104, PERMISSION_PACKAGE_CARD = 1105,
       PERMISSION_DETAILS_CARD = 1106 };
// Keep these values in sync with PermissionRequests.java. Cancellation is not a user denial.
enum { PERMISSION_DISMISSED = 0, PERMISSION_DENIED = 1, PERMISSION_ALLOWED = 2 };

typedef struct {
  enum GesherUiLanguage language;
  const WCHAR* package_name;
  const WCHAR* permissions;
  HFONT heading_font;
  HFONT brand_font;
  GesherHostTheme theme;
  GesherHostIcons icons;
  int decision;
} PermissionDialogState;

static HWND PermissionControl(HWND dialog, DWORD extra, const WCHAR* klass,
        const WCHAR* text, DWORD style, int id, int x, int y, int width, int height) {
  RECT bounds = {x, y, x + width, y + height};
  if (!MapDialogRect(dialog, &bounds)) return NULL;
  HWND control = CreateWindowExW(extra, klass, text, WS_CHILD | WS_VISIBLE | style,
      bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
      dialog, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
  if (control != NULL) {
    SendMessageW(control, WM_SETFONT, SendMessageW(dialog, WM_GETFONT, 0, 0), FALSE);
  }
  return control;
}

/* The permission decision has its own native process. Keep the trusted Win32
 * action controls, but render the enclosing surface as an Android-like card.
 * Never use an untrusted app window to solicit a privileged consent. */
static void PermissionRoundWindow(HWND dialog) {
  if (GesherHostHighContrast()) return; /* Preserve the system's native frame. */
  RECT bounds = {0};
  if (!GetWindowRect(dialog, &bounds)) return;
  HDC dc = GetDC(dialog);
  int dpi = dc != NULL ? GesherHostDpi(dialog, dc) : 96;
  if (dc != NULL) ReleaseDC(dialog, dc);
  int radius = MulDiv(28, dpi, 96);
  HRGN region = CreateRoundRectRgn(0, 0, bounds.right - bounds.left + 1,
      bounds.bottom - bounds.top + 1, radius, radius);
  if (region == NULL) return;
  /* SetWindowRgn takes ownership on success. */
  if (SetWindowRgn(dialog, region, TRUE) == 0) DeleteObject(region);
}

static void PermissionDrawCard(const DRAWITEMSTRUCT* item, const GesherHostTheme* theme) {
  if (item->CtlType != ODT_STATIC) return;
  HDC dc = item->hDC;
  BOOL contrast = theme->high_contrast;
  COLORREF fill = contrast ? GetSysColor(COLOR_WINDOW) : RGB(238, 241, 248);
  COLORREF edge = contrast ? GetSysColor(COLOR_WINDOWFRAME) : RGB(221, 226, 238);
  FillRect(dc, &item->rcItem, GesherHostSurface(theme));
  HBRUSH brush = CreateSolidBrush(fill);
  HPEN pen = CreatePen(PS_SOLID, 1, edge);
  if (brush != NULL && pen != NULL) {
    HGDIOBJ old_brush = SelectObject(dc, brush);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    const int radius = MulDiv(17, GesherHostDpi(item->hwndItem, dc), 96);
    RoundRect(dc, item->rcItem.left, item->rcItem.top,
        item->rcItem.right, item->rcItem.bottom, radius, radius);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
  }
  if (pen != NULL) DeleteObject(pen);
  if (brush != NULL) DeleteObject(brush);
}

static void PermissionSetFonts(HWND dialog, PermissionDialogState* state) {
  GesherHostSetFont(GetDlgItem(dialog, PERMISSION_HEADING), &state->heading_font, 160, FW_SEMIBOLD);
  GesherHostSetFont(GetDlgItem(dialog, PERMISSION_BRAND), &state->brand_font, 115, FW_BOLD);
}

static BOOL PermissionCreateControls(HWND dialog, PermissionDialogState* state) {
  GesherHostThemeInit(&state->theme, dialog);
  BOOL rtl = GesherUiRtl(state->language);
  BOOL rtl_layout = rtl || GesherDesktopRtl();
  if (rtl_layout) GesherSetNonclientRtl(dialog, TRUE);
  DWORD reading = rtl ? WS_EX_RTLREADING : 0;
  DWORD alignment = (rtl ? SS_RIGHT : SS_LEFT) | SS_NOPREFIX;

  HWND brand = PermissionControl(dialog, reading, L"STATIC",
      GesherUiText(state->language, "brand"),
      alignment, PERMISSION_BRAND, rtl_layout ? 86 : 20, 15, 224, 18);
  HWND heading = PermissionControl(dialog, reading, L"STATIC",
      GesherUiText(state->language, "permission_heading"),
      alignment, PERMISSION_HEADING, 20, 39, 290, 26);
  HWND app = PermissionControl(dialog, reading, L"STATIC",
      GesherUiText(state->language, "permission_app"),
      alignment, -1, 20, 70, 290, 14);

  /* Surface controls are decorative; package identity stays LTR, read-only,
   * selectable and exposed through the native accessibility tree. */
  HWND package_card = PermissionControl(dialog, 0, L"STATIC", L"",
      SS_OWNERDRAW | WS_CLIPSIBLINGS, PERMISSION_PACKAGE_CARD, 18, 86, 294, 31);
  HWND package = PermissionControl(dialog, WS_EX_LTRREADING, L"EDIT",
      state->package_name, ES_READONLY | ES_AUTOHSCROLL | ES_LEFT | WS_TABSTOP
          | (state->theme.high_contrast ? WS_BORDER : 0),
      PERMISSION_PACKAGE, 25, 91, 280, 21);
  HWND requested = PermissionControl(dialog, reading, L"STATIC",
      GesherUiText(state->language, "permission_requested"),
      alignment, -1, 20, 124, 290, 17);
  HWND details_card = PermissionControl(dialog, 0, L"STATIC", L"",
      SS_OWNERDRAW | WS_CLIPSIBLINGS, PERMISSION_DETAILS_CARD, 18, 143, 294, 56);
  HWND details = PermissionControl(dialog, reading, L"EDIT", state->permissions,
      ES_READONLY | ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP
      | (state->theme.high_contrast ? WS_BORDER : 0)
      | (rtl ? ES_RIGHT : ES_LEFT),
      PERMISSION_DETAILS, 25, 148, 280, 46);

  /* Denial is never promoted to a grant by keyboard default or close. */
  HWND deny = PermissionControl(dialog, 0, L"BUTTON",
      GesherUiText(state->language, "permission_deny"),
      BS_OWNERDRAW | WS_TABSTOP, IDNO, rtl_layout ? 124 : 110, 209, 96, 30);
  HWND allow = PermissionControl(dialog, 0, L"BUTTON",
      GesherUiText(state->language, "permission_allow"),
      BS_OWNERDRAW | WS_TABSTOP, IDYES, rtl_layout ? 20 : 214, 209, 96, 30);
  HWND close = PermissionControl(dialog, 0, L"BUTTON",
      GesherUiText(state->language, "android_app_close"),
      BS_OWNERDRAW | WS_TABSTOP, IDCANCEL, rtl_layout ? 20 : 256, 10, 54, 25);
  if (!brand || !heading || !app || !package_card || !package || !requested
      || !details_card || !details || !deny || !allow || !close) return FALSE;
  /* Decorative cards must not cover the text or intercept mouse selection. */
  const UINT place = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
  if (!SetWindowPos(package_card, HWND_BOTTOM, 0, 0, 0, 0, place)
      || !SetWindowPos(details_card, HWND_BOTTOM, 0, 0, 0, 0, place)) return FALSE;
  PermissionSetFonts(dialog, state);
  return TRUE;
}

static INT_PTR CALLBACK PermissionDialogProc(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam) {
  PermissionDialogState* state = (PermissionDialogState*)GetWindowLongPtrW(dialog, DWLP_USER);
  if (message == WM_INITDIALOG) {
    state = (PermissionDialogState*)lparam;
    SetLastError(0);
    LONG_PTR previous = SetWindowLongPtrW(dialog, DWLP_USER, (LONG_PTR)state);
    if (previous == 0 && GetLastError() != 0) { EndDialog(dialog, IDCANCEL); return FALSE; }
    if (!PermissionCreateControls(dialog, state)) {
      EndDialog(dialog, IDCANCEL);
      return FALSE;
    }
    PermissionRoundWindow(dialog);
    HWND deny = GetDlgItem(dialog, IDNO);
    SendMessageW(dialog, DM_SETDEFID, IDNO, 0);
    GesherHostSetIcons(dialog, &state->icons);
    // Request foreground once; never keep the consent window permanently topmost.
    if (!SetForegroundWindow(dialog)) {
      FLASHWINFO flash = {sizeof(flash), dialog, FLASHW_TRAY, 3, 0};
      FlashWindowEx(&flash);
    }
    SetFocus(deny);
    return FALSE;
  }
  if (state == NULL) return FALSE;
  if (message == WM_DRAWITEM && lparam != 0) {
    const DRAWITEMSTRUCT* item = (const DRAWITEMSTRUCT*)lparam;
    if (item->CtlType == ODT_STATIC && (item->CtlID == PERMISSION_PACKAGE_CARD
        || item->CtlID == PERMISSION_DETAILS_CARD)) {
      PermissionDrawCard(item, &state->theme);
      return TRUE;
    }
  }
  if (message == GESHER_HOST_REFONT) {
    /* Rebuild the region after DPI scaling, not inside WM_SIZE: SetWindowRgn
     * itself sends window-position notifications. */
    PermissionRoundWindow(dialog);
    PermissionSetFonts(dialog, state);
    return TRUE;
  }
  if (message == WM_CLOSE) { EndDialog(dialog, IDCANCEL); return TRUE; }
  if (message == WM_COMMAND) {
    int command = LOWORD(wparam);
    if (command == IDYES || command == IDNO || command == IDCANCEL) {
      state->decision = command == IDYES ? PERMISSION_ALLOWED
          : command == IDNO ? PERMISSION_DENIED : PERMISSION_DISMISSED;
      EndDialog(dialog, command);
      return TRUE;
    }
  }
  if (message == WM_DESTROY) {
    if (state->heading_font) DeleteObject(state->heading_font);
    if (state->brand_font) DeleteObject(state->brand_font);
    GesherHostThemeDispose(&state->theme);
    SetWindowLongPtrW(dialog, DWLP_USER, 0);
    return TRUE;
  }
  return GesherHostThemeEvent(dialog, &state->theme, message, wparam, lparam, PERMISSION_BRAND);
}

static int PermissionDialog(enum GesherUiLanguage language, const WCHAR* package_name, const WCHAR* permissions) {
  PermissionDialogState state = {0};
  state.language = language;
  state.package_name = package_name;
  state.permissions = permissions;
  union { DWORD alignment; WORD words[128]; } buffer = {0};
  DLGTEMPLATE* dialog = (DLGTEMPLATE*)buffer.words;
  /* High contrast retains Windows' standard non-client frame. */
  dialog->style = WS_POPUP | DS_CENTER | DS_SETFONT |
      (GesherHostHighContrast() ? (WS_CAPTION | WS_SYSMENU | DS_MODALFRAME) : 0);
  dialog->dwExtendedStyle = GesherUiRtl(language) ? WS_EX_RTLREADING : 0;
  dialog->cx = 330;
  dialog->cy = 250;
  WORD* at = (WORD*)(dialog + 1);
  *at++ = 0; // No menu.
  *at++ = 0; // Default dialog class.
  const WCHAR* title = GesherUiText(language, "permission_title");
  SIZE_T title_chars = wcslen(title) + 1;
  const WCHAR font[] = L"Segoe UI";
  if ((SIZE_T)(at - buffer.words) + title_chars + 1 + sizeof(font) / sizeof(font[0])
      > sizeof(buffer.words) / sizeof(buffer.words[0])) return PERMISSION_DISMISSED;
  for (SIZE_T i = 0; i < title_chars; ++i) *at++ = title[i];
  *at++ = 9;
  for (SIZE_T i = 0; i < sizeof(font) / sizeof(font[0]); ++i) *at++ = font[i];
  GesherHostLoadIcons(&state.icons);
  INT_PTR result = DialogBoxIndirectParamW(GetModuleHandleW(NULL), dialog, NULL, PermissionDialogProc, (LPARAM)&state);
  GesherHostFreeIcons(&state.icons);
  return result == -1 ? PERMISSION_DISMISSED : state.decision;
}
