/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
/*
 * The owner of a system-server dialog shown for an app (a question, the file
 * picker, the camera image framing, the dial confirmation, the print dialog):
 * the app's top-level window, so the dialog opens over the app and is modal to
 * it. Unowned, it can open behind the app, and an app whose thread waits for
 * the answer then looks frozen to the user. Shared by C (system-server JNI)
 * and C++ (the device and print services).
 */
#ifndef GESHER_DIALOG_OWNER_H
#define GESHER_DIALOG_OWNER_H

#include <windows.h>

typedef struct { DWORD pid; HWND window; } GesherDialogOwnerSearch;

/* The first visible, unowned top-level window of the process that is not a
 * tool or non-activating window (a toast, an overlay, an off-screen window):
 * the window the user would close. Windows calls it with its CALLBACK ABI. */
static inline BOOL CALLBACK GesherDialogOwnerFind(HWND window, LPARAM parameter) {
  GesherDialogOwnerSearch* search = (GesherDialogOwnerSearch*)parameter;
  DWORD pid = 0;
  GetWindowThreadProcessId(window, &pid);
  LONG_PTR extended = GetWindowLongPtrW(window, GWL_EXSTYLE);
  if (pid == search->pid && IsWindowVisible(window) && GetWindow(window, GW_OWNER) == NULL
      && (extended & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) == 0) {
    search->window = window;
    return FALSE;
  }
  return TRUE;
}

/* The owner window for a dialog shown for the app in process pid, or NULL
 * (pid 0, no such window, or a hung one). Owning a modal dialog disables the
 * owner, a call that waits for the owner's thread: a hung window is not
 * waited on, and the dialog opens unowned. */
static inline HWND GesherDialogOwner(DWORD pid) {
  GesherDialogOwnerSearch search = {pid, NULL};
  if (pid == 0) return NULL;
  EnumWindows(GesherDialogOwnerFind, (LPARAM)&search);
  if (search.window != NULL && IsHungAppWindow(search.window)) return NULL;
  return search.window;
}

#endif
