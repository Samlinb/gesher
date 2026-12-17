// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Gesher (devices track, docs/decisions/0099-nfc-reader-mode-over-pcsc.md): why
// an NFC reader-mode session was refused, as distinct HRESULTs that reach the
// application's own log (NfcHost, nfc_jni.cc) instead of one E_ACCESSDENIED.
// The protected binderd keeps no readable log, so its reasons travel this way.
// Header only, no dependencies: binderd includes it and links no Smart Card code.
#pragma once

#include <stdint.h>

namespace gesher::devices::nfc {

enum : int32_t {
  // binderd, before any host starts:
  kRefusedUnauthenticated = static_cast<int32_t>(0x80040A01),  // the peer did not authenticate
  kRefusedNotIsolatedApp = static_cast<int32_t>(0x80040A02),   // not an isolated application
  kRefusedSessionLimit = static_cast<int32_t>(0x80040A03),     // a second session, or 16 open
  kRefusedNoHost = static_cast<int32_t>(0x80040A04),           // no desktop media host
  // binderd, answering the host's policy question:
  kRefusedNoPolicyChannel = static_cast<int32_t>(0x80040A05),  // the system server attached none
  kRefusedPolicyLost = static_cast<int32_t>(0x80040A06),       // the channel failed and was dropped
  kRefusedByPolicy = static_cast<int32_t>(0x80040A07),         // ProtectedNfcPolicy said no (its log says why)
  // the desktop host:
  kRefusedNotLive = static_cast<int32_t>(0x80040A08),          // the requesting process is gone
  kRefusedNotForeground = static_cast<int32_t>(0x80040A09),    // its window is not Windows' foreground
};

inline bool IsRefusal(int32_t status) {
  const uint32_t value = static_cast<uint32_t>(status);
  return value >= 0x80040A01u && value <= 0x80040A09u;
}

inline const char* DescribeRefusal(int32_t status) {
  switch (status) {
    case kRefusedUnauthenticated: return "binderd: the process did not authenticate";
    case kRefusedNotIsolatedApp: return "binderd: not an isolated application";
    case kRefusedSessionLimit: return "binderd: this process already has a session, or 16 are open";
    case kRefusedNoHost: return "binderd: no desktop media host";
    case kRefusedNoPolicyChannel: return "binderd: the system server attached no capture policy channel";
    case kRefusedPolicyLost: return "binderd: the capture policy channel failed and was dropped";
    case kRefusedByPolicy: return "the system server's policy refused (see its Nfc log)";
    case kRefusedNotLive: return "the desktop host: the process is no longer live";
    case kRefusedNotForeground: return "the desktop host: the app's window is not in the foreground";
    default: return nullptr;
  }
}

}  // namespace gesher::devices::nfc
