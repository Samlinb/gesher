// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Gesher (devices track, docs/decisions/0099-nfc-reader-mode-over-pcsc.md): the
// PC/SC calls behind Android's NFC reader mode. Backend is the seam between the
// reader logic (nfc_reader.h) and Windows' smart-card service (winscard.dll):
// production uses WinScardBackend() only. Tests implement Backend themselves
// inside the test executable; no fake backend is linked into Gesher or can be
// selected at run time.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

namespace gesher::devices::nfc {

// PC/SC results use Windows' SCARD_* codes (winscard.h) so the real service's
// answers reach the caller unchanged. Only the codes the reader logic acts on
// are named here; any other value is reported as it was returned.
enum : int32_t {
  kScardSuccess = 0,
  kScardCancelled = static_cast<int32_t>(0x80100002),
  kScardInvalidParameter = static_cast<int32_t>(0x80100004),
  kScardInsufficientBuffer = static_cast<int32_t>(0x80100008),
  kScardUnknownReader = static_cast<int32_t>(0x80100009),
  kScardTimeout = static_cast<int32_t>(0x8010000A),
  kScardSharingViolation = static_cast<int32_t>(0x8010000B),
  kScardNoSmartcard = static_cast<int32_t>(0x8010000C),
  kScardProtoMismatch = static_cast<int32_t>(0x8010000F),
  kScardReaderUnavailable = static_cast<int32_t>(0x80100017),
  kScardNoService = static_cast<int32_t>(0x8010001D),
  kScardServiceStopped = static_cast<int32_t>(0x8010001E),
  kScardNoReadersAvailable = static_cast<int32_t>(0x8010002E),
  kScardCommDataLost = static_cast<int32_t>(0x8010002F),
  kScardUnresponsiveCard = static_cast<int32_t>(0x80100066),
  kScardRemovedCard = static_cast<int32_t>(0x80100069),
  kScardResetCard = static_cast<int32_t>(0x80100068),
};

// SCARD_STATE_* bits (winscard.h) reported by WaitForChange.
enum : uint32_t {
  kStateUnaware = 0x0000,
  kStateChanged = 0x0002,
  kStateUnknown = 0x0004,
  kStateUnavailable = 0x0008,
  kStateEmpty = 0x0010,
  kStatePresent = 0x0020,
  kStateExclusive = 0x0080,
  kStateInUse = 0x0100,
  kStateMute = 0x0200,
};

// The reader name PC/SC reserves for reader arrival and removal notifications.
inline constexpr char kPnpNotification[] = "\\\\?PnP?\\Notification";

struct ReaderState {
  std::string reader;       // UTF-8 reader name, or kPnpNotification
  uint32_t current = kStateUnaware;  // what the caller already knows
  uint32_t event = kStateUnaware;    // filled by WaitForChange
  // Filled by WaitForChange: the ATR of the card present, as the Smart Card
  // service reports it without connecting to the card.
  std::vector<uint8_t> atr;
};

using CardHandle = uint64_t;

// The transmission protocol negotiated for a connected card.
enum class Protocol : uint32_t { kT0 = 1, kT1 = 2 };

// How a card is connected. Exclusive keeps every other process away from the
// card; shared lets the Smart Card service's other clients (Windows'
// certificate propagation, a vendor's security services) keep their own
// connections, so commands must run inside a transaction.
enum class Share : uint32_t { kExclusive = 1, kShared = 2 };

class Backend {
 public:
  virtual ~Backend() = default;

  // The readers Windows currently exposes. kScardNoReadersAvailable means none;
  // an empty list is never reported as success with a missing service.
  virtual int32_t ListReaders(std::vector<std::string>* readers) = 0;

  // SCardGetStatusChange over `states`. Returns kScardTimeout when nothing
  // changed within `timeout_ms` and kScardCancelled after Cancel(). Never
  // connects to a card.
  virtual int32_t WaitForChange(std::vector<ReaderState>* states, uint32_t timeout_ms) = 0;

  // Ends a WaitForChange blocked on another thread (SCardCancel).
  virtual void Cancel() = 0;

  // Connects to the card in `reader` as `share` says, over T=0 or T=1,
  // whichever the reader negotiates, and returns the card's ATR and that protocol.
  virtual int32_t Connect(const std::string& reader, Share share, CardHandle* card,
                          std::vector<uint8_t>* atr, Protocol* protocol) = 0;

  // SCardBeginTransaction / SCardEndTransaction(SCARD_LEAVE_CARD): while a
  // transaction is open no other client's command reaches the card.
  virtual int32_t BeginTransaction(CardHandle card) = 0;
  virtual void EndTransaction(CardHandle card) = 0;

  // One command to the connected card over `protocol`, unchanged (for T=0, a
  // TPDU); `response` receives the answer's data and SW1 SW2.
  virtual int32_t Transmit(CardHandle card, Protocol protocol, const std::vector<uint8_t>& command,
                           std::vector<uint8_t>* response) = 0;

  // Whether the card connected as `card` is still the one in the field.
  virtual int32_t Status(CardHandle card) = 0;

  // Releases `card`. `reset` resets the card, so no state an application set
  // up (a selected application, an authenticated session) outlives its use;
  // a card connected shared is never reset, because other clients use it.
  virtual void Disconnect(CardHandle card, bool reset) = 0;
};

// Windows' smart-card service through winscard.dll, in the calling user's
// context (SCARD_SCOPE_USER). The process calling this must be the desktop
// user's: see the ADR's broker section for the protected runtime.
Backend& WinScardBackend();

}  // namespace gesher::devices::nfc
