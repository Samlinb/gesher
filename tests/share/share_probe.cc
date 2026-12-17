// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0

// Gesher: manual probe of the production Windows Share natives
// (tests/share/HUMAN_TEST.md). It opens a plain window, then the Windows
// Share UI for that window with a title, text and one file, through the same
// share::Start session the system server uses, and prints each state. With
// --preview it shares the text and no file, with the image as the package's
// thumbnail, which the target may read
// (the Android text share with a preview image, docs/windows-share.md).
//
// cl /nologo /std:c++17 /EHsc /W4 /WX tests\share\share_probe.cc
//    compat\devices\share_win.cc compat\devices\winrt.cc /Icompat\devices
//    ole32.lib user32.lib uuid.lib
// share_probe.exe [path-to-file]   (default: a new temporary text file)
// share_probe.exe --preview path-to-image

#include <windows.h>

#include <stdio.h>
#include <wchar.h>

#include <string>

#include "share_win.h"

namespace share = gesher::devices::share;

namespace {

LRESULT CALLBACK ProbeProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  if (message == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

void Pump(DWORD ms) {
  ULONGLONG until = GetTickCount64() + ms;
  MSG message;
  while (GetTickCount64() < until) {
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    Sleep(10);
  }
}

const char* Name(int state) {
  switch (state) {
    case share::kPreparing: return "preparing";
    case share::kShowing: return "showing";
    case share::kEnded: return "ended";
    default: return "failed";
  }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  std::wstring file;
  std::wstring preview;
  if (argc > 2 && wcscmp(argv[1], L"--preview") == 0) {
    wchar_t full[MAX_PATH];
    if (GetFullPathNameW(argv[2], MAX_PATH, full, nullptr) == 0) return 2;
    preview = full;
  } else if (argc > 1) {
    wchar_t full[MAX_PATH];
    if (GetFullPathNameW(argv[1], MAX_PATH, full, nullptr) == 0) return 2;
    file = full;
  } else {
    wchar_t directory[MAX_PATH];
    GetTempPathW(MAX_PATH, directory);
    file = std::wstring(directory) + L"gesher-share-probe.txt";
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return 2;
    const char text[] = "Gesher share probe file\r\n";
    DWORD written = 0;
    WriteFile(handle, text, sizeof(text) - 1, &written, nullptr);
    CloseHandle(handle);
  }
  printf("Share UI available: %s\n", share::Available() ? "yes" : "no");

  WNDCLASSEXW c = {};
  c.cbSize = sizeof(c);
  c.lpfnWndProc = ProbeProc;
  c.hInstance = GetModuleHandleW(nullptr);
  c.hCursor = LoadCursor(nullptr, IDC_ARROW);
  c.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  c.lpszClassName = L"GesherShareProbe";
  RegisterClassExW(&c);
  HWND window = CreateWindowExW(0, c.lpszClassName, L"Gesher share probe (the app window)",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                                800, 600, nullptr, nullptr, c.hInstance, nullptr);
  if (window == nullptr) return 3;
  SetForegroundWindow(window);
  Pump(500);

  share::Payload payload;
  payload.title = L"Gesher share probe";
  payload.has_text = true;
  payload.text = L"Text shared by the Gesher probe.";
  if (preview.empty()) {
    payload.files.push_back(file);
  } else {
    payload.preview = preview;
  }
  share::Session* session = share::Start(payload, GetCurrentProcessId());
  if (session == nullptr) return 4;
  int state = share::kPreparing;
  HRESULT error = S_OK;
  HRESULT preview_error = S_OK;
  printf("state: %s\n", Name(state));
  while (state == share::kPreparing || state == share::kShowing) {
    int next = share::Await(session, state, 50, &error, &preview_error);
    Pump(10);  // the application window stays responsive
    if (next != state) {
      state = next;
      printf("state: %s (0x%08lx)\n", Name(state), static_cast<unsigned long>(error));
    }
  }
  share::Release(session);
  if (!preview.empty()) {
    printf("preview: 0x%08lx (0: given to Windows)\n", static_cast<unsigned long>(preview_error));
  }
  printf("The session released the package; the file may now be removed: %ls\n",
         preview.empty() ? file.c_str() : preview.c_str());
  DestroyWindow(window);
  return state == share::kEnded ? 0 : 1;
}
