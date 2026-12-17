// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Gesher (devices track, docs/decisions/0099-nfc-reader-mode-over-pcsc.md): the
// reader-mode logic between Android's NfcAdapter and a PC/SC Backend (pcsc.h).
//
// What this layer reports is what the PC's contactless reader reports:
// - An NFC adapter exists only while Windows exposes a reader the user marked
//   as the PC's contactless (NFC) reader (ClassifyReader). The marking is the
//   user's explicit approval (maintainer decision, CONTRIBUTING.md): nothing
//   counts a reader by itself, not its name (a laptop's NFC interface may be
//   named "... Contacted SmartCard 0", and a contact reader may carry any
//   name), and PC/SC has no reliable contactless attribute. A contact-only
//   reader must not be marked.
// - A tag is delivered only for a card whose ATR is one a contactless reader
//   presents (ParseAtr): PC/SC Part 3's ISO/IEC 14443-4 ATR, or the T=0 ATR
//   carrying Calypso startup information that readers present for Calypso
//   transit cards. The ATR the Smart Card service reports without connecting
//   decides whether Gesher connects at all.
// - Transceive sends the application's APDU and returns the card's answer.
//   Over T=0 it uses ISO/IEC 7816-3's APDU transport (Le carried by GET
//   RESPONSE, 6Cxx re-sent with the right Le); nothing else is added. Commands
//   the PC/SC reader, not the card, would execute (class byte FF) are refused.
#pragma once

#include "pcsc.h"

#include <stdint.h>

#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gesher::devices::nfc {

// IsoDep's limit without extended-length APDUs (Android's IsoDep reports 261
// unless the controller supports extended length; PC/SC gives no portable way
// to learn a contactless reader's limit, so Gesher does not claim more).
inline constexpr size_t kMaxTransceiveLength = 261;

// The PC/SC Part 3 GET DATA pseudo-APDU for the card's UID (or PUPI for
// ISO/IEC 14443 Type B). The reader answers it; the card does not see it.
inline constexpr uint8_t kGetUid[] = {0xFF, 0xCA, 0x00, 0x00, 0x00};

enum class CardType {
  kNotContactless,  // no ATR a contactless reader presents: a contact card, or unknown
  kIso14443_4,      // PC/SC Part 3 ISO/IEC 14443-4 (ISO-DEP) ATR: Android's IsoDep
  kStorage,         // PC/SC Part 3 storage card (MIFARE Classic/Ultralight, FeliCa, ISO 15693)
  kCalypso,         // T=0 ATR with Calypso startup information (3B 6F 00 00 80 5A ...)
};

struct AtrInfo {
  CardType type = CardType::kNotContactless;
  // ISO-DEP: the ATR's historical bytes (Type A: ATS historical bytes;
  // Type B: ATQB application data, protocol info and MBLI/CID, per PC/SC Part 3).
  // Empty for the other types.
  std::vector<uint8_t> historical;
  // Storage cards: PC/SC Part 3's standard (SS) and card name (NN) bytes.
  uint8_t standard = 0;
  uint16_t name = 0;
};

// Parses an ATR: the interface bytes per ISO/IEC 7816-3 (TCK checked when a
// protocol other than T=0 is indicated), then the historical bytes as PC/SC
// Part 3 builds them for contactless cards, or as a Calypso card's
// (category 80, first compact-TLV object 5A: ten bytes of startup information).
AtrInfo ParseAtr(const std::vector<uint8_t>& atr);

// Whether a PC/SC reader name says it is a contactless (PICC/NFC) interface:
// the words "Contactless", "PICC", "NFC" or "CL", and not a "SAM" slot. A
// diagnostic hint for the user (Observation, nfc_reader_probe) only: it never
// classifies a reader (see ClassifyReader).
bool HasContactlessName(std::string_view name);

// The user's markings, by exact PC/SC reader name (the nfc-readers file,
// nfc_session.h's ParseReaderMarkings). Only a reader in `nfc` and not in
// `not_nfc` is the PC's NFC reader.
struct ReaderPolicy {
  std::vector<std::string> nfc;      // the user marked these as the PC's contactless readers
  std::vector<std::string> not_nfc;  // the user marked these as not NFC
};

enum class ReaderClass {
  kNfc,      // marked by the user: Gesher's NFC adapter
  kUnknown,  // not marked (a contact slot, or a contactless reader the user did not mark)
};

ReaderClass ClassifyReader(std::string_view name, const ReaderPolicy& policy);

// What the Smart Card service reports for a reader without connecting to its
// card: for diagnostics that help the user decide on a marking, never to
// create an adapter by itself (an adapter that exists only while a card lies
// on the reader would tell isNfcEnabled the wrong answer before the card comes).
struct Observation {
  std::string reader;
  ReaderClass reader_class = ReaderClass::kUnknown;
  bool name_hint = false;
  uint32_t state = kStateUnaware;  // SCARD_STATE_* bits, event count removed
  CardType card = CardType::kNotContactless;  // of the card present, if any
  size_t atr_length = 0;
};

// One SCardGetStatusChange over every reader, without waiting and without
// connecting to any card.
int32_t ObserveReaders(Backend& backend, const ReaderPolicy& policy,
                       std::vector<Observation>* observations);

// ISO/IEC 7816-4 short APDU cases (extended-length APDUs are kExtendedOrInvalid).
enum class ApduCase { kInvalid, kCase1, kCase2, kCase3, kCase4, kExtendedOrInvalid };
ApduCase ClassifyApdu(const std::vector<uint8_t>& command);

struct Tag {
  uint64_t serial = 0;  // per-TagReader discovery counter; 0 = no tag
  std::string reader;
  CardHandle card = 0;
  Protocol protocol = Protocol::kT1;
  Share share = Share::kExclusive;
  std::vector<uint8_t> id;  // GET DATA UID; empty if the reader did not answer it
  AtrInfo atr;
};

class TagReader {
 public:
  // `share`: kExclusive keeps other processes off the card while a tag is held;
  // kShared coexists with the Smart Card service's other clients: every
  // command sequence (GET DATA at discovery, each transceive with its T=0
  // GET RESPONSE exchanges) runs in one transaction, and the card is released
  // without a reset.
  // `shared_fallback` (with kExclusive): when the exclusive connection is
  // refused because another client holds a shared connection to the card
  // (Windows' certificate propagation, a vendor's security service), connect
  // shared instead, with the shared rules above. The tag says which it got.
  // `exclusive_wait_ms` (with shared_fallback): for this long after the card
  // arrived, a refused exclusive connection is retried (every kRetryMs) rather
  // than settled for shared: a client that probes each arriving card and lets
  // it go is waited out, one that keeps holding it is shared with.
  explicit TagReader(Backend& backend, ReaderPolicy policy = {},
                     Share share = Share::kExclusive, bool shared_fallback = false,
                     uint32_t exclusive_wait_ms = 0)
      : backend_(backend), policy_(std::move(policy)), share_(share),
        shared_fallback_(shared_fallback && share == Share::kExclusive),
        exclusive_wait_ms_(exclusive_wait_ms) {}
  TagReader(const TagReader&) = delete;
  TagReader& operator=(const TagReader&) = delete;

  // The readers ClassifyReader counts as NFC now. Never connects to a card.
  // kScardSuccess with an empty list means no reader is justified as NFC,
  // including when the Smart Card service does not run (Windows stops it
  // while the PC has no reader: SCARD_E_NO_SERVICE, SCARD_E_SERVICE_STOPPED).
  int32_t ContactlessReaders(std::vector<std::string>* readers);

  // Waits up to `timeout_ms` for a card that entered an NFC reader's field,
  // has a deliverable ATR and has not been delivered since it arrived. On
  // success the card is connected and `tag` owns it until Release. Returns
  // kScardTimeout when no new card arrived, kScardCancelled after Cancel, and
  // kScardNoReadersAvailable when no NFC reader is present.
  int32_t NextTag(uint32_t timeout_ms, Tag* tag);

  // IsoDep.transceive: one command APDU to the tag's card, the card's whole
  // answer (data and SW1 SW2) back. kScardRemovedCard means the tag was lost.
  int32_t Transceive(const Tag& tag, const std::vector<uint8_t>& command,
                     std::vector<uint8_t>* response);

  // Whether the tag's card is still in the field (Tag presence check).
  int32_t Present(const Tag& tag);

  // Disconnects the tag's card, resetting it when it was connected exclusively.
  // Idempotent.
  void Release(Tag* tag);

  // Ends a NextTag blocked on another thread.
  void Cancel() { backend_.Cancel(); }

 private:
  struct Slot {
    std::string reader;
    uint32_t state = kStateUnaware;
    std::vector<uint8_t> atr;  // as last reported without connecting
    bool delivered = false;    // the card now present was already handled
    uint64_t arrived_ms = 0;   // when the card now present was first seen
  };

  int32_t Refresh();
  int32_t TryConnect(Slot* slot, Tag* tag);
  int32_t TransceiveT0(const Tag& tag, ApduCase apdu_case, const std::vector<uint8_t>& command,
                       std::vector<uint8_t>* response);

  Backend& backend_;
  ReaderPolicy policy_;
  Share share_;
  bool shared_fallback_;
  uint32_t exclusive_wait_ms_;
  std::mutex mutex_;  // card operations; NextTag's wait runs without it
  std::vector<Slot> slots_;
  uint32_t pnp_state_ = kStateUnaware;
  bool listed_ = false;
  uint64_t serial_ = 0;
};

}  // namespace gesher::devices::nfc
