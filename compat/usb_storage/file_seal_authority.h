// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../binder/file_seal_inspection.h"
#include <cstdlib>

namespace gesher::usb_storage {
// Only the authenticated, service-created broker supplies this capability.
// Duplicate its exact already-open object: no PID/path or desired access is
// accepted. Metadata stays here; the reply contains only the seal bit mask.
inline DWORD InspectBrokerFileSeals(HANDLE broker, uint64_t value, HANDLE desktop_token, uint32_t* seals) {
  if (!broker || !value || value > INTPTR_MAX || !seals) return ERROR_INVALID_PARAMETER;
  *seals = 0;
  HANDLE captured = nullptr;
  if (!DuplicateHandle(broker, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value)),
      GetCurrentProcess(), &captured, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  struct Close { HANDLE value; ~Close() { CloseHandle(value); } } pin{captured};
  DWORD status = binder::InspectFileSeals(captured, seals);
  if (status == ERROR_ACCESS_DENIED && desktop_token) {
    // Desktop documents may intentionally exclude SYSTEM. The already chosen
    // WTS user may supply metadata if its own ACL allows it; no privileges are
    // enabled and neither token nor metadata handle goes back to the broker.
    if (!ImpersonateLoggedOnUser(desktop_token)) return GetLastError();
    status = binder::InspectFileSeals(captured, seals);
    if (!RevertToSelf()) std::abort();
  }
  return status;
}
}
