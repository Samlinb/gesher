// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Standalone launcher/dexopt fixtures use real spawning, I/O, jobs and waits.
// They do not start the protected system server or its capture-policy broker.
// Reaching that distinct boundary must fail the fixture, never fake admission.
#include <windows.h>
#include <cstdio>
#include <cstdlib>

namespace gesher::binder_endpoint {
bool OpenCapturePolicy(HANDLE*, const char**, DWORD*) {
  std::fputs("FAIL: standalone fixture entered protected capture-policy admission\n", stderr);
  std::abort();
}
}
