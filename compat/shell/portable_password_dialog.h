// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../locale/ui_locale.h"
#include "../usb_storage/private_device_control.h"
#include <cstring>
#include <vector>

namespace gesher::shell {
namespace portable_password {
struct Dialog {
  bool setup = false, failed = false;
  std::wstring profile;
  GesherUiLanguage language = GesherUiCurrentLanguage();
  std::shared_ptr<usb_storage::PortableUnlockSecret> result;
  bool ui_failed = false;
};
inline HWND Control(HWND dialog, const wchar_t* kind, const wchar_t* text, DWORD style,
                    int id, int x, int y, int width, int height) {
  RECT bounds{x, y, x + width, y + height}; MapDialogRect(dialog, &bounds);
  HWND control = CreateWindowExW(0, kind, text, WS_CHILD | WS_VISIBLE | style,
      bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
      dialog, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
  if (control) SendMessageW(control, WM_SETFONT, SendMessageW(dialog, WM_GETFONT, 0, 0), TRUE);
  return control;
}
inline std::shared_ptr<usb_storage::PortableUnlockSecret> Read(HWND dialog, int id) {
  const HWND edit = GetDlgItem(dialog, id); const int length = GetWindowTextLengthW(edit);
  if (length < 0 || length > 2048) return {};
  auto secret = std::make_shared<usb_storage::PortableUnlockSecret>();
  secret->value.resize(static_cast<size_t>(length) + 1);
  static_assert(sizeof(char16_t) == sizeof(wchar_t));
  const int copied = GetWindowTextW(edit, reinterpret_cast<wchar_t*>(secret->value.data()), length + 1);
  if (copied != length) return {};
  secret->value.resize(static_cast<size_t>(length)); return secret;
}
inline INT_PTR CALLBACK Procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  auto* state = reinterpret_cast<Dialog*>(GetWindowLongPtrW(window, DWLP_USER));
  if (message == WM_INITDIALOG) {
    state = reinterpret_cast<Dialog*>(lparam); SetWindowLongPtrW(window, DWLP_USER, lparam);
    const auto text = [state](const char* key) { return GesherUiText(state->language, key); };
    SetWindowTextW(window, text(state->setup ? "portable_setup_title" : "portable_unlock_title"));
    bool okay = Control(window, L"STATIC", text(state->setup ? "portable_setup_note" : "portable_unlock_note"), 0, 10, 8, 8, 276, 34) != nullptr;
    okay &= Control(window, L"STATIC", state->profile.c_str(), SS_PATHELLIPSIS, 11, 8, 44, 276, 22) != nullptr;
    okay &= Control(window, L"STATIC", text("portable_password"), 0, 12, 8, 70, 276, 12) != nullptr;
    okay &= Control(window, L"EDIT", L"", WS_TABSTOP | WS_BORDER | ES_PASSWORD | ES_AUTOHSCROLL, 100, 8, 83, 276, 15) != nullptr;
    SendDlgItemMessageW(window, 100, EM_SETLIMITTEXT, 2048, 0);
    if (state->setup) {
      okay &= Control(window, L"STATIC", text("portable_confirm_password"), 0, 13, 8, 103, 276, 12) != nullptr;
      okay &= Control(window, L"EDIT", L"", WS_TABSTOP | WS_BORDER | ES_PASSWORD | ES_AUTOHSCROLL, 101, 8, 116, 276, 15) != nullptr;
      SendDlgItemMessageW(window, 101, EM_SETLIMITTEXT, 2048, 0);
    }
    const int error_y = state->setup ? 136 : 104, button_y = state->setup ? 170 : 138;
    okay &= Control(window, L"STATIC", state->failed ? text("portable_unlock_failed") : L"", 0, 14, 8, error_y, 276, 30) != nullptr;
    okay &= Control(window, L"BUTTON", text("cp_dialog_ok"), WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK, 126, button_y, 76, 16) != nullptr;
    okay &= Control(window, L"BUTTON", text("chooser_cancel"), WS_TABSTOP | BS_PUSHBUTTON, IDCANCEL, 208, button_y, 76, 16) != nullptr;
    if (!okay) { state->ui_failed = true; EndDialog(window, IDCANCEL); return TRUE; }
    SendMessageW(window, DM_SETDEFID, IDOK, 0);
    SetFocus(GetDlgItem(window, 100)); return FALSE;
  }
  if (!state) return FALSE;
  if (message == WM_COMMAND && LOWORD(wparam) == IDOK) {
    auto password = Read(window, 100);
    const char* error = !password || password->value.empty() ? "portable_password_empty" : nullptr;
    if (!error) {
      const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
          reinterpret_cast<const wchar_t*>(password->value.data()), static_cast<int>(password->value.size()),
          nullptr, 0, nullptr, nullptr);
      if (bytes <= 0 || bytes > 4096) error = "portable_password_invalid";
    }
    if (!error && state->setup) {
      auto confirmation = Read(window, 101);
      if (!confirmation || password->value != confirmation->value) error = "portable_password_mismatch";
    }
    if (error) { SetDlgItemTextW(window, 14, GesherUiText(state->language, error)); return TRUE; }
    state->result = std::move(password); EndDialog(window, IDOK); return TRUE;
  }
  if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wparam) == IDCANCEL)) {
    EndDialog(window, IDCANCEL); return TRUE;
  }
  if (message == WM_DESTROY) { SetDlgItemTextW(window, 100, L""); SetDlgItemTextW(window, 101, L""); }
  return FALSE;
}
} // namespace portable_password

inline DWORD PromptPortablePassword(bool setup, bool failed, const std::wstring& profile,
    std::shared_ptr<usb_storage::PortableUnlockSecret>* result) {
  if (!result || *result) return ERROR_INVALID_PARAMETER;
  portable_password::Dialog state; state.setup = setup; state.failed = failed; state.profile = profile;
  DLGTEMPLATE frame{}; frame.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT;
  frame.dwExtendedStyle = GesherUiRtl(state.language) ? WS_EX_LAYOUTRTL : 0;
  frame.cx = 292; frame.cy = setup ? 194 : 162;
  std::vector<WORD> resource((sizeof(frame) + 1) / 2, 0);
  std::memcpy(resource.data(), &frame, sizeof(frame));
  resource.insert(resource.end(), {0, 0, 0, 9}); // no menu/class/title; font point size
  for (wchar_t ch : L"Segoe UI") resource.push_back(static_cast<WORD>(ch));
  const INT_PTR answer = DialogBoxIndirectParamW(GetModuleHandleW(nullptr),
      reinterpret_cast<const DLGTEMPLATE*>(resource.data()), nullptr,
      portable_password::Procedure, reinterpret_cast<LPARAM>(&state));
  if (answer == -1 || state.ui_failed) return ERROR_GEN_FAILURE;
  if (answer != IDOK || !state.result) return ERROR_CANCELLED;
  *result = std::move(state.result); return ERROR_SUCCESS;
}
} // namespace gesher::shell
