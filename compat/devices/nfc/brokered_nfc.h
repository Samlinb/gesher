// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Gesher (devices track, docs/decisions/0099-nfc-reader-mode-over-pcsc.md, "the
// broker boundary"): reader mode for an app process in an AppContainer. The app
// process never calls PC/SC. It opens an NFC connection to binderd
// (binder_endpoint::OpenNfc); binderd authenticates the peer and relays it to
// the closed desktop-user host (desktop_media_host.cc, kind kNfc), or on a
// developer device serves it itself. The host runs a DirectSession over the
// Smart Card service as the desktop user and asks the policy (system_server,
// over the capture-policy channel: android.permission.NFC for the
// authenticated uid, the installation, the foreground) before it starts and
// every 50 ms while the session lasts; a refusal ends the session and releases
// the card (resetting it when it was held exclusively).
//
// The pipe carries only reader-mode operations: start with the technology
// flags, next tag (serial, card type, id, historical bytes), transceive
// (serial, APDU) and its answer, presence, release, stop. It never carries a
// reader name, an SCardControl code, a CLA FF APDU or a PC/SC handle; the
// readers come from the user's markings that the host was started with.
#pragma once

#include "nfc_session.h"

#include <windows.h>

#include <functional>
#include <memory>

namespace gesher::devices::nfc {

inline constexpr uint32_t kBrokerMagic = 0x3143464E;  // "NFC1"
inline constexpr uint32_t kBrokerVersion = 1;
// The longest NextTag wait one request may ask the host for: the host
// re-checks the policy between requests.
inline constexpr uint32_t kMaxPollMs = 250;

// The app side. `pipe` is a connection binderd authenticated (taken over:
// closed by the session, or here on failure). Returns null with `status` set
// when the broker refused the session (kAccessDenied) or was unreachable.
std::unique_ptr<Session> OpenBrokeredSession(HANDLE pipe, uint32_t flags, int32_t* status);

// How long a session tolerates the app's window not being Windows' foreground
// (ADR 0099's foreground rule), and how long it prefers an exclusive connection.
// - transient: any moment without the foreground shorter than this is ignored.
//   GetForegroundWindow is briefly null or another window while activation
//   moves (a click, a flyout, the shell's device-arrival UI).
// - held tag: while the session holds a card the app was given in the
//   foreground, exchanges with that card go on this long after the foreground
//   was last seen, so a read the user started is not cut in the middle. A new
//   card is never delivered without the foreground (transient rule only).
inline constexpr uint32_t kForegroundTransientMs = 1000;
inline constexpr uint32_t kForegroundHeldTagMs = 15000;

struct BrokerPolicy {
  std::function<bool()> live;        // the requesting process is still the broker's peer
  // May this app start reader mode now? kScardSuccess, or why not: a refusal
  // code (nfc_refusal.h) or kAccessDenied, which reaches the app unchanged.
  std::function<int32_t()> start;
  std::function<bool()> authorized;  // may it still use it? (asked every 50 ms)
  std::function<bool()> finish;      // the session ended
  // Is the app's window Windows' foreground now? Asked with `authorized`; a
  // session without it (empty) has no foreground rule beyond `start`'s.
  std::function<bool()> foreground = {};
  uint32_t foreground_transient_ms = kForegroundTransientMs;
  uint32_t foreground_held_tag_ms = kForegroundHeldTagMs;
  // DirectSession's exclusive preference (nfc_session.h).
  uint32_t exclusive_wait_ms = kExclusiveWaitMs;
};

// The host side: serves one app's session on `pipe` until it stops, the pipe
// breaks or the policy refuses. `readers` is the user's markings.
void ServeBrokeredNfc(HANDLE pipe, Backend& backend, const ReaderPolicy& readers,
                      const BrokerPolicy& policy);

// The protected system server's android.hardware.nfc. Its Windows identity may
// not use the Smart Card service, so it asks the desktop-user host how many
// readers the user's markings count as NFC now. Only that bounded count crosses:
// no reader name, state, ATR or card. The host connects to no card.
inline constexpr uint32_t kMaxReaderCount = 64;

// The system server side: `pipe` is binderd's reader query
// (binder_endpoint::OpenNfcReaderQuery), taken over and closed here.
int32_t QueryBrokeredReaderCount(HANDLE pipe, uint32_t* count);

// The host side of that query.
void ServeBrokeredReaderCount(HANDLE pipe, Backend& backend, const ReaderPolicy& readers);

// The system server asks while PackageManagerService starts, so every start
// waits for the answer. QueryBrokeredReaderCount over a connection `open`
// makes, asked again only while the connection itself is lost (kBrokerLost:
// binderd or the desktop-user host is not up yet), every kReaderCountRetryMs
// and with no new attempt after `budget_ms`. The host's own answer is final,
// including no reader (the Smart Card service not running, as on a PC
// without one, is counted as none there).
inline constexpr uint32_t kReaderCountRetryMs = 500;
inline constexpr uint32_t kReaderCountBudgetMs = 3000;
int32_t CountBrokeredReaders(const std::function<HANDLE()>& open, uint32_t budget_ms,
                             uint32_t* count);

}  // namespace gesher::devices::nfc
