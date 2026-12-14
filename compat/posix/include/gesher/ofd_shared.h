// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <cstdint>
namespace gesher {
// Shared transport layout used by the OFD owner and authenticated FD broker.
struct OfdShared {
  uint64_t magic;
  uint32_t version;
  volatile LONG flags;
  char pipe_gate[33];
  volatile LONG pipe_native;
  volatile LONG pipe_transition;
  char revocation[33];
};
static_assert(sizeof(OfdShared) == 96);
}
