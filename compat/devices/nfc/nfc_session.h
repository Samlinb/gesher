// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Gesher (devices track, docs/decisions/0099-nfc-reader-mode-over-pcsc.md): one
// application's reader-mode session, what android.nfc's natives (nfc_jni.cc)
// drive. Two implementations:
// - DirectSession: TagReader over a PC/SC Backend in the calling process. The
//   unprotected runtime's app process (the desktop user's own) uses it with
//   WinScardBackend(); the protected runtime's desktop host uses it to serve
//   the broker (brokered_nfc.h).
// - The brokered session (brokered_nfc.h): the same operations over a pipe the
//   broker authenticated, for an app process in an AppContainer, which never
//   calls PC/SC itself.
// A session holds at most one tag: a newer card replaces it, as a card that
// leaves a phone's field and another that enters it would.
#pragma once

#include "nfc_reader.h"
#include "nfc_refusal.h"

#include <stdint.h>

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace gesher::devices::nfc {

// NfcAdapter.FLAG_READER_NFC_A / _B. The ATR of an ISO-DEP or Calypso card
// does not say whether it answered over Type A or Type B, so a session started
// with either flag delivers both; one started with neither (only NFC-F, NFC-V
// or barcode, which PC/SC readers do not expose portably) delivers nothing.
inline constexpr uint32_t kFlagNfcA = 0x1;
inline constexpr uint32_t kFlagNfcB = 0x2;

// Results beyond the SCARD_* codes (pcsc.h), as HRESULTs.
enum : int32_t {
  // The broker's policy refused the session or a command (permission,
  // foreground, the installation is no longer current).
  kAccessDenied = static_cast<int32_t>(0x80070005),  // E_ACCESSDENIED
  // The broker connection ended (the broker or the host went away, or the
  // policy revoked the session and the host closed it).
  kBrokerLost = static_cast<int32_t>(0x8007006D),  // HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE)
};

// What an application learns about a discovered tag: the parts of Tag and
// IsoDep that come from the card, nothing else.
struct TagInfo {
  uint64_t serial = 0;  // the session's handle for the tag; 0 = none
  CardType type = CardType::kNotContactless;  // kIso14443_4 or kCalypso
  std::vector<uint8_t> id;          // the reader's GET DATA answer; may be empty
  std::vector<uint8_t> historical;  // kIso14443_4: the ATR's historical bytes; else empty
};

// The bounds a session enforces on what crosses it.
inline constexpr size_t kMaxIdLength = 16;           // UIDs are 4, 7 or 10 bytes, PUPIs 4
inline constexpr size_t kMaxHistoricalLength = 15;  // an ATR has at most 15 historical bytes
inline constexpr size_t kMaxResponseLength = 65538;  // 64 KiB of data and SW1 SW2

class Session {
 public:
  virtual ~Session() = default;

  // Waits up to `timeout_ms` for a new tag. kScardTimeout when none came,
  // kScardNoReadersAvailable when no NFC reader is present now.
  virtual int32_t NextTag(uint32_t timeout_ms, TagInfo* tag) = 0;

  // IsoDep.transceive on the tag `serial`. kScardRemovedCard (or
  // kScardResetCard) when the tag was lost or replaced.
  virtual int32_t Transceive(uint64_t serial, const std::vector<uint8_t>& command,
                             std::vector<uint8_t>* response) = 0;

  // Whether the tag `serial` is still in the field and held by this session.
  virtual int32_t Present(uint64_t serial) = 0;

  // Gives the tag up (a card held exclusively is reset). Idempotent.
  virtual void Release(uint64_t serial) = 0;
};

// The user's reader markings as stored in the `nfc-readers` file (the desktop
// Gesher directory; docs/devices.md): entries separated by new lines or '|',
// each "+NAME" (the PC's contactless NFC reader: the user's approval, the only
// way a reader counts) or "-NAME" (not NFC), NAME the exact PC/SC reader name.
// Anything else, and entries beyond the bounds, is ignored.
inline constexpr size_t kMaxMarkingsText = 4096;
inline constexpr size_t kMaxMarkings = 16;
ReaderPolicy ParseReaderMarkings(std::string_view text);

// Whether `markings`, the `nfc-readers` text as this process read it, marks no
// reader as NFC however ParseReaderMarkings reads the same file elsewhere: true
// only when ParseReaderMarkings(markings) marks none and no entry is '+' and a
// name, with '\r' and U+FEFF dropped anywhere (protected_runtime_session.cc
// drops them before starting the desktop-user host), at any length and past
// kMaxMarkings. The reader count is then 0 without asking PC/SC or the host;
// where the two readings could differ, it answers false and the count is
// asked as before.
bool MarksNoNfcReader(std::string_view markings);

// How long after a card arrives a session keeps asking for an exclusive
// connection before it settles for a shared one (TagReader's exclusive_wait_ms).
// Windows' own Smart Card clients connect to every card that arrives: the
// Smart Card Device Enumeration service (the device-arrival sound) and
// Certificate Propagation probe it with their own SELECTs and may reset it
// when they finish. A shared tag lets their commands fall between the app's,
// and their reset makes the app's tag lost mid-read; they are done within
// about a second, so waiting that long for exclusive access avoids both.
inline constexpr uint32_t kExclusiveWaitMs = 1500;

// TagReader in this process. The connection is exclusive, or shared when
// another client of the Smart Card service still holds the card
// `exclusive_wait_ms` after it arrived (TagReader's shared_fallback).
class DirectSession final : public Session {
 public:
  DirectSession(Backend& backend, ReaderPolicy policy, uint32_t flags,
                uint32_t exclusive_wait_ms = kExclusiveWaitMs);
  ~DirectSession() override;
  DirectSession(const DirectSession&) = delete;
  DirectSession& operator=(const DirectSession&) = delete;

  int32_t NextTag(uint32_t timeout_ms, TagInfo* tag) override;
  int32_t Transceive(uint64_t serial, const std::vector<uint8_t>& command,
                     std::vector<uint8_t>* response) override;
  int32_t Present(uint64_t serial) override;
  void Release(uint64_t serial) override;

  // Whether the held tag (if any) is connected shared: for diagnostics only.
  bool HeldShared();

  // Whether the session holds a delivered tag now (the broker's foreground rule).
  bool HoldsTag();

 private:
  TagReader reader_;
  const bool polls_;
  std::mutex mutex_;  // current_
  Tag current_;
};

// The readers ClassifyReader counts as the PC's NFC readers now, for
// PackageManager's android.hardware.nfc. Never connects to a card.
int32_t ContactlessReaders(Backend& backend, const ReaderPolicy& policy,
                           std::vector<std::string>* readers);

}  // namespace gesher::devices::nfc
