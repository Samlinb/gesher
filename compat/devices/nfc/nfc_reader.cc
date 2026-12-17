// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Gesher (devices track, docs/decisions/0099-nfc-reader-mode-over-pcsc.md): see
// nfc_reader.h. Nothing here sends a command to a card on its own initiative:
// discovery connects only to a card whose reported ATR is deliverable (which
// powers it, as entering an NFC field does) and asks the reader for the UID;
// every other command comes from the application, carried over T=0 by the
// GET RESPONSE exchanges ISO/IEC 7816-3 defines for its APDU cases.

#include "nfc_reader.h"

#include <algorithm>
#include <chrono>

namespace gesher::devices::nfc {
namespace {

// PC/SC Part 3's registered application provider identifier for storage cards.
constexpr uint8_t kPcscRid[] = {0xA0, 0x00, 0x00, 0x03, 0x06};

// While a card is present but could not be connected (another process holds it
// exclusively for a moment), look again this often instead of waiting for the
// next state change, which may never come.
constexpr uint32_t kRetryMs = 100;

// An internal result: the present card is not one Gesher delivers as a tag.
constexpr int32_t kSkipped = 1;

// Bounds of the T=0 GET RESPONSE loop: an answer of at most 64 KiB in at most
// 256 exchanges (a card that keeps answering 61xx forever is not followed).
constexpr size_t kMaxResponse = 65536;
constexpr int kMaxGetResponses = 256;

std::vector<std::string> Words(std::string_view name) {
  std::vector<std::string> words;
  std::string word;
  for (char c : name) {
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
      word.push_back(c);
    } else if (c >= 'A' && c <= 'Z') {
      word.push_back(static_cast<char>(c - 'A' + 'a'));
    } else if (!word.empty()) {
      words.push_back(word);
      word.clear();
    }
  }
  if (!word.empty()) words.push_back(word);
  return words;
}

bool Has(const std::vector<std::string>& words, std::string_view word) {
  return std::find(words.begin(), words.end(), word) != words.end();
}

bool Listed(const std::vector<std::string>& list, std::string_view name) {
  return std::find(list.begin(), list.end(), name) != list.end();
}

uint64_t NowMs() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool Deliverable(CardType type) {
  return type == CardType::kIso14443_4 || type == CardType::kCalypso;
}

// Calypso cards' historical bytes: category indicator 80, then compact-TLV
// objects (ISO/IEC 7816-4 8.1.1) whose first is tag 5 with ten bytes, the
// Calypso startup information. The objects must fill the bytes exactly.
bool CalypsoHistorical(const uint8_t* bytes, size_t length) {
  if (length < 12 || bytes[0] != 0x80 || bytes[1] != 0x5A) return false;
  size_t i = 1;
  while (i < length) {
    const size_t object = bytes[i] & 0x0F;
    if (i + 1 + object > length) return false;
    i += 1 + object;
  }
  return i == length;
}

// What the Smart Card service answers when the PC has no reader now. Windows
// stops the service when the last reader is removed, and on a PC without one it
// does not run, so a context cannot be established (SCARD_E_NO_SERVICE, or
// SCARD_E_SERVICE_STOPPED for a context it stopped under): that is no reader,
// as SCARD_E_NO_READERS_AVAILABLE is, not a failure to ask again.
bool NoReaders(int32_t rc) {
  return rc == kScardNoReadersAvailable || rc == kScardNoService || rc == kScardServiceStopped;
}

uint16_t StatusWord(const std::vector<uint8_t>& response) {
  if (response.size() < 2) return 0;
  return static_cast<uint16_t>((response[response.size() - 2] << 8) | response.back());
}

}  // namespace

AtrInfo ParseAtr(const std::vector<uint8_t>& atr) {
  AtrInfo info;
  if (atr.size() < 2 || atr[0] != 0x3B) return info;
  // Interface bytes (ISO/IEC 7816-3 8.2): T0 and each TDi say which of
  // TA/TB/TC/TD follow; TCK is present when any protocol other than T=0 is
  // indicated.
  size_t i = 2;
  uint8_t present = atr[1] >> 4;
  bool tck = false;
  for (;;) {
    i += (present & 1) + ((present >> 1) & 1) + ((present >> 2) & 1);
    if (!(present & 8)) break;
    if (i >= atr.size()) return info;
    const uint8_t td = atr[i++];
    if ((td & 0x0F) != 0) tck = true;
    present = td >> 4;
  }
  const size_t historical = atr[1] & 0x0F;
  if (atr.size() != i + historical + (tck ? 1 : 0)) return info;
  if (tck) {
    uint8_t check = 0;
    for (size_t j = 1; j < atr.size(); ++j) check ^= atr[j];  // T0..TCK XOR to zero
    if (check != 0) return info;
  }
  const auto begin = atr.begin() + static_cast<std::ptrdiff_t>(i);
  const auto end = begin + static_cast<std::ptrdiff_t>(historical);

  // PC/SC Part 3: 3B 8n 80 01 <n historical bytes> TCK.
  if ((atr[1] & 0xF0) == 0x80 && atr[2] == 0x80 && atr[3] == 0x01 && i == 4) {
    // Storage cards: 80 4F 0C <RID A0 00 00 03 06> SS NN NN 00 00 00 00.
    if (historical == 15 && begin[0] == 0x80 && begin[1] == 0x4F && begin[2] == 0x0C &&
        std::equal(std::begin(kPcscRid), std::end(kPcscRid), begin + 3)) {
      info.type = CardType::kStorage;
      info.standard = begin[8];
      info.name = static_cast<uint16_t>((begin[9] << 8) | begin[10]);
      return info;
    }
    info.type = CardType::kIso14443_4;
    info.historical.assign(begin, end);
    return info;
  }
  if (CalypsoHistorical(atr.data() + i, historical)) info.type = CardType::kCalypso;
  return info;
}

bool HasContactlessName(std::string_view name) {
  const std::vector<std::string> words = Words(name);
  if (Has(words, "sam")) return false;  // the SAM slot of a combined reader
  return Has(words, "contactless") || Has(words, "picc") || Has(words, "nfc") ||
         Has(words, "cl");
}

ReaderClass ClassifyReader(std::string_view name, const ReaderPolicy& policy) {
  // Only the user's explicit marking counts a reader (maintainer decision): no
  // name, attribute or card makes a reader the PC's NFC reader by itself.
  if (Listed(policy.not_nfc, name)) return ReaderClass::kUnknown;
  return Listed(policy.nfc, name) ? ReaderClass::kNfc : ReaderClass::kUnknown;
}

int32_t ObserveReaders(Backend& backend, const ReaderPolicy& policy,
                       std::vector<Observation>* observations) {
  observations->clear();
  std::vector<std::string> readers;
  int32_t rc = backend.ListReaders(&readers);
  if (NoReaders(rc)) return kScardSuccess;
  if (rc != kScardSuccess) return rc;
  std::vector<ReaderState> states;
  for (const std::string& reader : readers) {
    states.push_back(ReaderState{reader, kStateUnaware, kStateUnaware, {}});
  }
  rc = backend.WaitForChange(&states, 0);
  if (rc != kScardSuccess) return rc;
  for (const ReaderState& state : states) {
    Observation observation;
    observation.reader = state.reader;
    observation.reader_class = ClassifyReader(state.reader, policy);
    observation.name_hint = HasContactlessName(state.reader);
    observation.state = state.event & 0xFFFF & ~kStateChanged;
    if (state.event & kStatePresent) {
      observation.card = ParseAtr(state.atr).type;
      observation.atr_length = state.atr.size();
    }
    observations->push_back(observation);
  }
  return kScardSuccess;
}

ApduCase ClassifyApdu(const std::vector<uint8_t>& command) {
  if (command.size() < 4) return ApduCase::kInvalid;
  if (command.size() == 4) return ApduCase::kCase1;
  if (command.size() == 5) return ApduCase::kCase2;
  const size_t lc = command[4];
  if (lc == 0) return ApduCase::kExtendedOrInvalid;
  if (command.size() == 5 + lc) return ApduCase::kCase3;
  if (command.size() == 6 + lc) return ApduCase::kCase4;
  return ApduCase::kExtendedOrInvalid;
}

int32_t TagReader::ContactlessReaders(std::vector<std::string>* readers) {
  readers->clear();
  std::vector<std::string> all;
  const int32_t rc = backend_.ListReaders(&all);
  if (NoReaders(rc)) return kScardSuccess;
  if (rc != kScardSuccess) return rc;
  for (const std::string& reader : all) {
    if (ClassifyReader(reader, policy_) == ReaderClass::kNfc) readers->push_back(reader);
  }
  return kScardSuccess;
}

int32_t TagReader::Refresh() {
  std::vector<std::string> readers;
  const int32_t rc = ContactlessReaders(&readers);
  if (rc != kScardSuccess) return rc;
  std::vector<Slot> slots;
  for (const std::string& reader : readers) {
    auto old = std::find_if(slots_.begin(), slots_.end(),
                            [&](const Slot& slot) { return slot.reader == reader; });
    if (old != slots_.end()) {
      slots.push_back(*old);
    } else {
      Slot slot;
      slot.reader = reader;
      slots.push_back(slot);
    }
  }
  slots_ = std::move(slots);
  listed_ = true;
  return kScardSuccess;
}

int32_t TagReader::TryConnect(Slot* slot, Tag* tag) {
  // The ATR the service reported without connecting decides whether Gesher
  // powers the card at all: storage cards, contact cards and unknown ATRs are
  // never connected.
  if (!Deliverable(ParseAtr(slot->atr).type)) {
    slot->delivered = true;
    return kSkipped;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  CardHandle card = 0;
  std::vector<uint8_t> atr;
  Protocol protocol = Protocol::kT1;
  Share share = share_;
  int32_t rc = backend_.Connect(slot->reader, share, &card, &atr, &protocol);
  if (rc == kScardSharingViolation && shared_fallback_) {
    // Right after the card arrived, another client is most likely probing it
    // (Windows' device enumeration, certificate propagation): wait for it to
    // let go, as a shared tag would interleave its commands with the app's.
    if (NowMs() - slot->arrived_ms < exclusive_wait_ms_) return rc;
    // Another client keeps a shared connection to every card (the reader is
    // INUSE): share the card with it rather than never delivering the tag. A
    // card someone holds exclusively refuses this too, and is retried later.
    share = Share::kShared;
    rc = backend_.Connect(slot->reader, share, &card, &atr, &protocol);
  }
  if (rc != kScardSuccess) return rc;
  AtrInfo info = ParseAtr(atr);
  if (!Deliverable(info.type)) {
    // The card changed between the report and the connection: not a tag.
    // Nothing was sent to it; leave it as it is until it is removed.
    backend_.Disconnect(card, false);
    slot->delivered = true;
    return kSkipped;
  }
  std::vector<uint8_t> id;
  // A Calypso-form card is sent nothing here: the reader that presents it by
  // its own ATR may pass the pseudo-APDU (class FF) on to the card, which fails
  // (SCARD_E_COMM_DATA_LOST on the reader this was observed on) and was seen to
  // leave the card answering the application's next commands with 6D00. Its tag
  // has no id, as when the reader does not answer GET DATA.
  if (info.type != CardType::kCalypso) {
    std::vector<uint8_t> command(std::begin(kGetUid), std::end(kGetUid));
    std::vector<uint8_t> response;
    if (share == Share::kShared) {
      rc = backend_.BeginTransaction(card);
      if (rc != kScardSuccess) {
        backend_.Disconnect(card, false);
        return rc;
      }
    }
    rc = backend_.Transmit(card, protocol, command, &response);
    if (share == Share::kShared) backend_.EndTransaction(card);
    if (rc == kScardSuccess && StatusWord(response) == 0x9000) {
      id.assign(response.begin(), response.end() - 2);
    } else if (rc == kScardRemovedCard || rc == kScardResetCard) {
      backend_.Disconnect(card, false);
      return rc;
    }
  }
  slot->delivered = true;
  tag->serial = ++serial_;
  tag->reader = slot->reader;
  tag->card = card;
  tag->protocol = protocol;
  tag->share = share;
  tag->id = std::move(id);
  tag->atr = std::move(info);
  return kScardSuccess;
}

int32_t TagReader::NextTag(uint32_t timeout_ms, Tag* tag) {
  const uint64_t deadline = NowMs() + timeout_ms;
  for (;;) {
    if (!listed_) {
      const int32_t rc = Refresh();
      if (rc != kScardSuccess) return rc;
    }
    bool retry = false;
    for (Slot& slot : slots_) {
      if (!(slot.state & kStatePresent) || slot.delivered || (slot.state & kStateMute)) continue;
      const int32_t rc = TryConnect(&slot, tag);
      if (rc == kScardSuccess) return rc;
      if (rc == kScardSharingViolation) {
        retry = true;
      } else if (rc != kSkipped && rc != kScardNoSmartcard && rc != kScardRemovedCard &&
                 rc != kScardResetCard) {
        // A card that would not answer (mute, wrong protocol) is not a tag;
        // do not power it up again until it leaves the field.
        slot.delivered = true;
      }
    }
    const uint64_t now = NowMs();
    if (now >= deadline) return slots_.empty() ? kScardNoReadersAvailable : kScardTimeout;
    uint32_t wait = static_cast<uint32_t>(std::min<uint64_t>(deadline - now, UINT32_MAX - 1));
    if (retry) wait = std::min(wait, kRetryMs);

    std::vector<ReaderState> states;
    states.push_back(ReaderState{kPnpNotification, pnp_state_, kStateUnaware, {}});
    for (const Slot& slot : slots_) {
      states.push_back(ReaderState{slot.reader, slot.state, kStateUnaware, {}});
    }
    const int32_t rc = backend_.WaitForChange(&states, wait);
    if (rc == kScardTimeout) continue;
    if (rc == kScardUnknownReader) {
      listed_ = false;  // a reader left between listing and waiting
      continue;
    }
    if (rc != kScardSuccess) {
      if (rc != kScardCancelled) listed_ = false;
      return rc;
    }
    if (states.size() != slots_.size() + 1) return kScardInvalidParameter;
    if (states[0].event & kStateChanged) {
      pnp_state_ = states[0].event & ~kStateChanged;
      listed_ = false;  // a reader arrived or left
    }
    for (size_t i = 0; i < slots_.size(); ++i) {
      const uint32_t event = states[i + 1].event;
      if (!(event & kStateChanged)) continue;
      Slot& slot = slots_[i];
      // The card left the field, or (the reader's insertion/removal count in
      // the high word moved) another card took its place between two waits.
      if (!(event & kStatePresent) || (event >> 16) != (slot.state >> 16)) slot.delivered = false;
      if ((event & kStatePresent) &&
          (!(slot.state & kStatePresent) || (event >> 16) != (slot.state >> 16))) {
        slot.arrived_ms = NowMs();
      }
      slot.state = event & ~kStateChanged;
      slot.atr = (event & kStatePresent) ? states[i + 1].atr : std::vector<uint8_t>();
      if (event & (kStateUnknown | kStateUnavailable)) listed_ = false;
    }
  }
}

// ISO/IEC 7816-3 12.2: an APDU over T=0. Case 4 goes out without Le and its
// answer is fetched with GET RESPONSE when the card says 61xx; case 2 is sent
// again with the length the card names in 6Cxx. The data and the final status
// word are the card's own; Gesher adds no status of its own.
int32_t TagReader::TransceiveT0(const Tag& tag, ApduCase apdu_case,
                                const std::vector<uint8_t>& command,
                                std::vector<uint8_t>* response) {
  // Every T=0 answer ends with SW1 SW2. One without them is a failed exchange
  // (SCARD_E_COMM_DATA_LOST), never data or a status word to make up.
  const auto exchange = [&](const std::vector<uint8_t>& out, std::vector<uint8_t>* in) -> int32_t {
    const int32_t result = backend_.Transmit(tag.card, tag.protocol, out, in);
    if (result == kScardSuccess && in->size() < 2) return kScardCommDataLost;
    return result;
  };
  std::vector<uint8_t> tpdu = command;
  if (apdu_case == ApduCase::kCase1) tpdu.push_back(0x00);  // P3 = 0
  if (apdu_case == ApduCase::kCase4) tpdu.pop_back();       // Le travels in GET RESPONSE
  std::vector<uint8_t> answer;
  int32_t rc = exchange(tpdu, &answer);
  if (rc != kScardSuccess) return rc;
  if (apdu_case == ApduCase::kCase2 && (StatusWord(answer) >> 8) == 0x6C) {
    tpdu[4] = answer.back();
    rc = exchange(tpdu, &answer);
    if (rc != kScardSuccess) return rc;
  }
  bool collect = apdu_case == ApduCase::kCase2 || apdu_case == ApduCase::kCase4;
  if ((apdu_case == ApduCase::kCase3 || apdu_case == ApduCase::kCase4) && command[1] == 0xA4 &&
      (command[3] & 0x0C) != 0x0C /* P2 asks for no FCI */ && answer.size() == 2 &&
      StatusWord(answer) == 0x9000) {
    // Android's IsoDep hands a SELECT to the card as it is and returns whatever
    // the card answers: a Calypso card answers a SELECT by AID with its FCI,
    // and apps read the card's serial number and startup information from it.
    // A contactless reader that presents the card as T=0 answers the SELECT with
    // the status word alone and keeps the FCI for a GET RESPONSE (the probe run
    // on a real Rav-Kav card: SELECT with or without Le -> 9000 and no data,
    // GET RESPONSE Le 00 -> 6C24, GET RESPONSE Le 24 -> the 36-byte FCI and
    // 9000; the app, given the empty answer, failed in its own parser). So the
    // FCI is asked for. A card with nothing pending answers GET RESPONSE with an
    // error and the SELECT's 9000 stays as it was; GET RESPONSE only reads.
    std::vector<uint8_t> get = {command[0], 0xC0, 0x00, 0x00, 0x00};
    std::vector<uint8_t> second;
    int32_t get_rc = exchange(get, &second);
    if (get_rc == kScardSuccess && (StatusWord(second) >> 8) == 0x6C) {
      get[4] = second.back();
      get_rc = exchange(get, &second);
    }
    if (get_rc == kScardSuccess && second.size() > 2 && StatusWord(second) == 0x9000) {
      answer = std::move(second);
      collect = true;
    }
  }
  if (!collect) {
    *response = std::move(answer);
    return kScardSuccess;
  }
  std::vector<uint8_t> data(answer.begin(), answer.end() - 2);
  uint16_t sw = StatusWord(answer);
  for (int round = 0; (sw >> 8) == 0x61; ++round) {
    if (round == kMaxGetResponses) break;
    // GET RESPONSE in the command's own class (its logical channel and
    // secure-messaging bits), for the length the card announced.
    std::vector<uint8_t> get = {command[0], 0xC0, 0x00, 0x00, static_cast<uint8_t>(sw & 0xFF)};
    rc = exchange(get, &answer);
    if (rc != kScardSuccess) return rc;
    if ((StatusWord(answer) >> 8) == 0x6C) {
      get[4] = answer.back();
      rc = exchange(get, &answer);
      if (rc != kScardSuccess) return rc;
    }
    if (data.size() + answer.size() - 2 > kMaxResponse) return kScardInvalidParameter;
    data.insert(data.end(), answer.begin(), answer.end() - 2);
    sw = StatusWord(answer);
  }
  data.push_back(static_cast<uint8_t>(sw >> 8));
  data.push_back(static_cast<uint8_t>(sw & 0xFF));
  *response = std::move(data);
  return kScardSuccess;
}

int32_t TagReader::Transceive(const Tag& tag, const std::vector<uint8_t>& command,
                              std::vector<uint8_t>* response) {
  response->clear();
  if (tag.card == 0 || command.empty() || command.size() > kMaxTransceiveLength) {
    return kScardInvalidParameter;
  }
  // CLA FF is PC/SC's reader class: the reader would execute it (load keys,
  // change its configuration, send raw frames) instead of the tag. Android's
  // IsoDep addresses the tag only, so such commands are not forwarded.
  if (command[0] == 0xFF) return kScardInvalidParameter;
  ApduCase apdu_case = ApduCase::kInvalid;
  if (tag.protocol == Protocol::kT0) {
    // T=0 carries short APDUs only; an extended-length APDU would need
    // ENVELOPE, which the card may not support, so it is refused.
    apdu_case = ClassifyApdu(command);
    if (apdu_case == ApduCase::kInvalid || apdu_case == ApduCase::kExtendedOrInvalid) {
      return kScardInvalidParameter;
    }
  }
  std::lock_guard<std::mutex> lock(mutex_);
  // Shared: the APDU and the GET RESPONSE exchanges that carry its answer run
  // in one transaction, so no other client's command falls between them.
  if (tag.share == Share::kShared) {
    const int32_t rc = backend_.BeginTransaction(tag.card);
    if (rc != kScardSuccess) return rc;
  }
  const int32_t rc = tag.protocol == Protocol::kT0
                         ? TransceiveT0(tag, apdu_case, command, response)
                         : backend_.Transmit(tag.card, tag.protocol, command, response);
  if (tag.share == Share::kShared) backend_.EndTransaction(tag.card);
  return rc;
}

int32_t TagReader::Present(const Tag& tag) {
  if (tag.card == 0) return kScardRemovedCard;
  std::lock_guard<std::mutex> lock(mutex_);
  return backend_.Status(tag.card);
}

void TagReader::Release(Tag* tag) {
  if (tag->card != 0) {
    std::lock_guard<std::mutex> lock(mutex_);
    // A card connected shared is used by other clients too: leave it as it is.
    backend_.Disconnect(tag->card, tag->share == Share::kExclusive);
  }
  *tag = Tag{};
}

}  // namespace gesher::devices::nfc
