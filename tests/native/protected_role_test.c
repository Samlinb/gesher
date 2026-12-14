// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Isolated role-query fixture. These exports model the native identity boundary;
// they neither register a protected process nor obtain a production capability.
#include "../../compat/usb_storage/protected_runtime_role.h"
#include <stdio.h>

static bool enabled;
static int binder_role = -1;
__declspec(dllexport) int gesher_binder_system_server_role_v1(void) { return binder_role; }
__declspec(dllexport) bool gesher_protected_runtime_enabled(void) { return enabled; }
#ifndef GESHER_TEST_MISSING_SERVER_QUERY
static bool server;
__declspec(dllexport) bool gesher_protected_runtime_system_server(void) { return server; }
#endif

int main(void) {
  if (GesherProtectedSystemServerRole() != -1) return 1;
  enabled = true;
  if (GesherProtectedSystemServerRole() != 0) return 2;
#ifdef GESHER_TEST_MISSING_SERVER_QUERY
  if (GesherProtectedSystemServerRole() != 0) return 3;
#else
  server = true;
  if (GesherProtectedSystemServerRole() != 1) return 3;
#endif
  enabled = false;
  if (GesherProtectedSystemServerRole() != -1) return 4;
  binder_role = 1;
  if (GesherProtectedSystemServerRole() != 1) return 5;
  binder_role = 0;
  if (GesherProtectedSystemServerRole() != 0) return 6;
  binder_role = 42;
  if (GesherProtectedSystemServerRole() != 0) return 7;
  // Private runtime role remains authoritative over the developer endpoint.
  enabled = true;
  binder_role = 1;
#ifndef GESHER_TEST_MISSING_SERVER_QUERY
  server = false;
#endif
  if (GesherProtectedSystemServerRole() != 0) return 8;
  puts("Protected native role queries: 8 checks; explicit executable-query fixture");
  return 0;
}
