// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Host contracts of the NFC reader-mode logic (compat/devices/nfc/nfc_reader.h,
// docs/decisions/0099-nfc-reader-mode-over-pcsc.md) over a PC/SC backend that
// exists only in this test executable. The ATRs, UIDs and APDUs below are
// synthetic values built from the PC/SC Part 3, ISO/IEC 7816-3/-4 and Calypso
// ATR formats; none comes from a real card. The production backend
// (pcsc_win.cc) is exercised by nfc_reader_probe, never by this test.

#include "nfc/nfc_reader.h"

#include <stdio.h>

#include <chrono>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace gesher::devices::nfc;

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    fprintf(stderr, "FAIL: %s\n", what);
  }
}

using Bytes = std::vector<uint8_t>;

// 3B 8n 80 01 <historical> TCK with a correct TCK.
Bytes ContactlessAtr(const Bytes& historical) {
  Bytes atr = {0x3B, static_cast<uint8_t>(0x80 | historical.size()), 0x80, 0x01};
  atr.insert(atr.end(), historical.begin(), historical.end());
  uint8_t tck = 0;
  for (size_t i = 1; i < atr.size(); ++i) tck ^= atr[i];
  atr.push_back(tck);
  return atr;
}

// T=0 only (TB1, TC1, no TD1, no TCK), category 80, compact-TLV 5A with ten
// synthetic bytes, then the status indicator 82 90 00.
Bytes CalypsoAtr() {
  return {0x3B, 0x6F, 0x00, 0x00, 0x80, 0x5A, 0x10, 0x11, 0x12, 0x13,
          0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x82, 0x90, 0x00};
}

const Bytes kIsoDepHistorical = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x01};
const Bytes kStorageHistorical = {0x80, 0x4F, 0x0C, 0xA0, 0x00, 0x00, 0x03, 0x06,
                                  0x03, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
const Bytes kContactAtr = {0x3B, 0x65, 0x00, 0x00, 0x20, 0x63, 0xCB, 0xA0, 0x00};
const Bytes kUid = {0x01, 0x02, 0x03, 0x04};

struct FakeCard {
  Bytes atr;
  Protocol protocol = Protocol::kT1;
  Bytes uid_answer;  // the reader's answer to GET DATA, SW included
  int sharing_violations = 0;
  int32_t connect_error = kScardSuccess;
  // T=0 behaviour: the answer a case 4 command produces (fetched by GET
  // RESPONSE in chunks of at most `chunk` bytes) and the length a case 2
  // command must ask for.
  Bytes t0_answer;
  size_t chunk = 256;
  uint8_t t0_case2_length = 4;
  // A contactless reader behind T=0: a SELECT (with or without Le) gets the
  // status word alone and the FCI waits for a GET RESPONSE.
  bool select_holds_fci = false;
  // A reader that loses the answer: from the T=0 exchange numbered
  // `short_after` on (counted from 0 per connection), every answer is
  // `short_answer`, shorter than a status word.
  size_t short_after = SIZE_MAX;
  Bytes short_answer;
};

struct FakeReader {
  std::string name;
  bool present = false;
  int other_clients = 0;  // other processes connected shared (reader INUSE)
  FakeCard card;
  uint32_t generation = 1;  // changes whenever the card is inserted or removed
};

struct Connection {
  std::string reader;
  uint32_t generation = 0;
  Bytes pending;  // T=0: answer bytes GET RESPONSE has not fetched yet
  Share share = Share::kExclusive;
  int depth = 0;  // open transactions
  size_t t0_exchanges = 0;
};

class FakeBackend final : public Backend {
 public:
  std::vector<FakeReader> readers;
  std::map<CardHandle, Connection> connections;
  std::vector<std::pair<std::string, Bytes>> transmitted;  // reader, command
  std::vector<std::string> connects;
  std::vector<Share> shares;
  std::vector<std::pair<CardHandle, bool>> disconnects;  // handle, reset
  int transactions = 0;
  int transaction_errors = 0;   // nested, unbalanced, or open at disconnect
  int outside_transaction = 0;  // commands on a shared connection outside a transaction
  int32_t begin_error = kScardSuccess;
  bool cancelled = false;
  CardHandle next = 100;

  FakeReader* Find(const std::string& name) {
    for (auto& reader : readers) if (reader.name == name) return &reader;
    return nullptr;
  }

  void Insert(const std::string& name, FakeCard card) {
    FakeReader* reader = Find(name);
    reader->card = card;
    reader->present = true;
    ++reader->generation;
  }

  void Remove(const std::string& name) {
    FakeReader* reader = Find(name);
    reader->present = false;
    ++reader->generation;
  }

  int32_t list_error = kScardSuccess;  // e.g. the Smart Card service not running

  int32_t ListReaders(std::vector<std::string>* out) override {
    out->clear();
    if (list_error != kScardSuccess) return list_error;
    for (const auto& reader : readers) out->push_back(reader.name);
    return out->empty() ? kScardNoReadersAvailable : kScardSuccess;
  }

  uint32_t Actual(const std::string& name) {
    if (name == kPnpNotification) return static_cast<uint32_t>(readers.size()) << 16;
    FakeReader* reader = Find(name);
    if (reader == nullptr) return kStateUnknown;
    return (reader->generation << 16) | (reader->present ? kStatePresent : kStateEmpty) |
           (reader->other_clients > 0 ? kStateInUse : 0);
  }

  int32_t WaitForChange(std::vector<ReaderState>* states, uint32_t timeout_ms) override {
    if (cancelled) return kScardCancelled;
    for (const auto& state : *states) {
      if (state.reader != kPnpNotification && Find(state.reader) == nullptr) return kScardUnknownReader;
    }
    bool changed = false;
    for (auto& state : *states) {
      const uint32_t actual = Actual(state.reader);
      FakeReader* reader = Find(state.reader);
      state.atr = reader != nullptr && reader->present ? reader->card.atr : Bytes();
      if ((state.current & ~kStateChanged) != actual) {
        state.event = actual | kStateChanged;
        changed = true;
      } else {
        state.event = actual;
      }
    }
    if (changed) return kScardSuccess;
    std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms < 5 ? timeout_ms : 5));
    return kScardTimeout;
  }

  void Cancel() override { cancelled = true; }

  int32_t Connect(const std::string& name, Share share, CardHandle* card, Bytes* atr,
                  Protocol* protocol) override {
    connects.push_back(name);
    shares.push_back(share);
    FakeReader* reader = Find(name);
    if (reader == nullptr) return kScardReaderUnavailable;
    if (!reader->present) return kScardNoSmartcard;
    if (reader->card.sharing_violations > 0) {
      --reader->card.sharing_violations;
      return kScardSharingViolation;
    }
    if (reader->card.connect_error != kScardSuccess) return reader->card.connect_error;
    if (share == Share::kExclusive && reader->other_clients > 0) return kScardSharingViolation;
    *card = next++;
    connections[*card] = Connection{name, reader->generation, {}, share, 0};
    *atr = reader->card.atr;
    *protocol = reader->card.protocol;
    return kScardSuccess;
  }

  // A T=0 card: answers TPDUs as ISO/IEC 7816-3 describes.
  int32_t AnswerT0(Connection* connection, const FakeCard& card, const Bytes& tpdu, Bytes* out) {
    if (tpdu.size() < 5) {
      *out = {0x67, 0x00};  // a T=0 TPDU always has P3
      return kScardSuccess;
    }
    const size_t p3 = tpdu[4];
    if (card.select_holds_fci && tpdu[1] == 0xA4 && p3 != 0 && tpdu.size() == 5 + p3) {
      connection->pending = card.t0_answer;
      *out = {0x90, 0x00};
      return kScardSuccess;
    }
    if (tpdu[1] == 0xC0) {  // GET RESPONSE
      const size_t wanted = p3 == 0 ? 256 : p3;
      if (connection->pending.empty()) {
        *out = {0x6F, 0x00};
        return kScardSuccess;
      }
      if (wanted > connection->pending.size()) {
        *out = {0x6C, static_cast<uint8_t>(connection->pending.size())};
        return kScardSuccess;
      }
      out->assign(connection->pending.begin(), connection->pending.begin() + wanted);
      connection->pending.erase(connection->pending.begin(), connection->pending.begin() + wanted);
      const size_t left = std::min(connection->pending.size(), card.chunk);
      if (left > 0) {
        out->push_back(0x61);
        out->push_back(static_cast<uint8_t>(left == 256 ? 0 : left));
      } else {
        out->push_back(0x90);
        out->push_back(0x00);
      }
      return kScardSuccess;
    }
    if (tpdu.size() == 5 && p3 != 0 && tpdu[1] == 0xB0) {  // case 2: READ BINARY
      if (p3 != card.t0_case2_length) {
        *out = {0x6C, card.t0_case2_length};
        return kScardSuccess;
      }
      out->assign(p3, 0xAB);
      out->push_back(0x90);
      out->push_back(0x00);
      return kScardSuccess;
    }
    if (tpdu.size() == 5 + p3) {  // case 1 (P3 = 0), case 3, or case 4 without Le
      if (p3 == 0 || card.t0_answer.empty() || tpdu[1] != 0xA4) {  // only SELECT answers data
        *out = {0x90, 0x00};
        return kScardSuccess;
      }
      connection->pending = card.t0_answer;
      const size_t first = std::min(connection->pending.size(), card.chunk);
      *out = {0x61, static_cast<uint8_t>(first == 256 ? 0 : first)};
      return kScardSuccess;
    }
    *out = {0x67, 0x00};  // e.g. a case 4 TPDU that still carries Le
    return kScardSuccess;
  }

  int32_t Transmit(CardHandle card, Protocol protocol, const Bytes& command,
                   Bytes* response) override {
    response->clear();
    auto connection = connections.find(card);
    if (connection == connections.end()) return kScardInvalidParameter;
    FakeReader* reader = Find(connection->second.reader);
    transmitted.emplace_back(connection->second.reader, command);
    if (connection->second.share == Share::kShared && connection->second.depth == 0) {
      ++outside_transaction;
    }
    if (reader == nullptr || !reader->present || reader->generation != connection->second.generation) {
      return kScardRemovedCard;
    }
    if (protocol != reader->card.protocol) return kScardProtoMismatch;
    if (command == Bytes(std::begin(kGetUid), std::end(kGetUid))) {
      *response = reader->card.uid_answer;
      return kScardSuccess;
    }
    if (protocol == Protocol::kT0) {
      if (connection->second.t0_exchanges++ >= reader->card.short_after) {
        *response = reader->card.short_answer;
        return kScardSuccess;
      }
      return AnswerT0(&connection->second, reader->card, command, response);
    }
    // T=1: echo the command back followed by 90 00, so forwarding is observable.
    *response = command;
    response->push_back(0x90);
    response->push_back(0x00);
    return kScardSuccess;
  }

  int32_t BeginTransaction(CardHandle card) override {
    auto connection = connections.find(card);
    if (connection == connections.end()) return kScardInvalidParameter;
    if (begin_error != kScardSuccess) return begin_error;
    if (connection->second.depth != 0) ++transaction_errors;
    ++connection->second.depth;
    ++transactions;
    return kScardSuccess;
  }

  void EndTransaction(CardHandle card) override {
    auto connection = connections.find(card);
    if (connection == connections.end() || connection->second.depth == 0) {
      ++transaction_errors;
      return;
    }
    --connection->second.depth;
  }

  int32_t Status(CardHandle card) override {
    auto connection = connections.find(card);
    if (connection == connections.end()) return kScardInvalidParameter;
    FakeReader* reader = Find(connection->second.reader);
    return reader != nullptr && reader->present &&
                   reader->generation == connection->second.generation
               ? kScardSuccess
               : kScardRemovedCard;
  }

  void Disconnect(CardHandle card, bool reset) override {
    auto connection = connections.find(card);
    if (connection != connections.end() && connection->second.depth != 0) ++transaction_errors;
    disconnects.emplace_back(card, reset);
    connections.erase(card);
  }

  size_t TransmittedTo(const std::string& reader) const {
    size_t count = 0;
    for (const auto& entry : transmitted) count += entry.first == reader;
    return count;
  }
};

FakeReader Reader(const char* name) {
  FakeReader reader;
  reader.name = name;
  return reader;
}

FakeCard Card(const Bytes& atr) {
  FakeCard card;
  card.atr = atr;
  return card;
}

FakeCard IsoDepCard() {
  FakeCard card = Card(ContactlessAtr(kIsoDepHistorical));
  card.uid_answer = kUid;
  card.uid_answer.push_back(0x90);
  card.uid_answer.push_back(0x00);
  return card;
}

FakeCard CalypsoCard() {
  FakeCard card = Card(CalypsoAtr());
  card.protocol = Protocol::kT0;
  card.uid_answer = {0x6A, 0x81};  // a reader that does not answer GET DATA for this card
  return card;
}

const char kContactless[] = "Example Corp Contactless SmartCard 0";
const char kContacted[] = "Example Corp Contacted SmartCard 0";

ReaderPolicy Marked(const char* reader) {
  ReaderPolicy policy;
  policy.nfc.push_back(reader);
  return policy;
}

// How many readers a fresh TagReader over `policy` lists, or -1 on failure.
int ContactlessReadersOf(Backend& backend, const ReaderPolicy& policy) {
  TagReader reader(backend, policy);
  std::vector<std::string> list;
  return reader.ContactlessReaders(&list) == kScardSuccess ? static_cast<int>(list.size()) : -1;
}

void ReaderNames() {
  Check(HasContactlessName("Broadcom Corp Contactless SmartCard 0"), "contactless word");
  Check(!HasContactlessName("Broadcom Corp Contacted SmartCard 0"), "contacted: no hint");
  Check(HasContactlessName("ACS ACR1252 1S CL Reader PICC 0"), "PICC interface");
  Check(!HasContactlessName("ACS ACR1252 1S CL Reader SAM 0"), "SAM slot of a CL reader");
  Check(HasContactlessName("Identiv uTrust 3700 F CL Reader 0"), "CL word");
  Check(HasContactlessName("Example NFC Reader 0"), "NFC word");
  Check(!HasContactlessName("Generic Smart Card Reader Interface 0"), "generic reader");
  Check(!HasContactlessName("ACS ACR122 0"), "unnamed contactless reader: no hint");
  Check(!HasContactlessName("ClearCard Reader 0"), "CL must be a whole word");
  Check(!HasContactlessName(""), "empty name");

  // Only the user's marking counts a reader (maintainer decision): a name never does.
  const ReaderPolicy none;
  Check(ClassifyReader(kContactless, none) == ReaderClass::kUnknown,
        "a contactless name alone is not NFC");
  Check(ClassifyReader("Example NFC Reader PICC 0", none) == ReaderClass::kUnknown,
        "no name word makes a reader NFC");
  Check(ClassifyReader(kContacted, none) == ReaderClass::kUnknown,
        "an unhelpful name alone is not NFC");
  Check(ClassifyReader(kContactless, Marked(kContactless)) == ReaderClass::kNfc,
        "a marked reader is NFC");
  Check(ClassifyReader(kContacted, Marked(kContacted)) == ReaderClass::kNfc,
        "a marking makes a misleadingly named reader NFC");
  Check(ClassifyReader("Example Contacted SmartCard 1", Marked(kContacted)) ==
            ReaderClass::kUnknown,
        "a marking names one reader exactly");
  ReaderPolicy denied = Marked(kContactless);
  denied.not_nfc.push_back(kContactless);
  Check(ClassifyReader(kContactless, denied) == ReaderClass::kUnknown,
        "a not-NFC marking wins");
}

void Atrs() {
  AtrInfo iso = ParseAtr(ContactlessAtr(kIsoDepHistorical));
  Check(iso.type == CardType::kIso14443_4, "ISO-DEP ATR");
  Check(iso.historical == kIsoDepHistorical, "ISO-DEP historical bytes");
  AtrInfo empty = ParseAtr(ContactlessAtr({}));
  Check(empty.type == CardType::kIso14443_4 && empty.historical.empty(), "no historical bytes");
  AtrInfo storage = ParseAtr(ContactlessAtr(kStorageHistorical));
  Check(storage.type == CardType::kStorage, "storage ATR");
  Check(storage.standard == 0x03 && storage.name == 0x0001, "storage SS and NN");
  Bytes bad = ContactlessAtr(kIsoDepHistorical);
  bad.back() ^= 0x01;
  Check(ParseAtr(bad).type == CardType::kNotContactless, "bad TCK");
  Bytes short_atr = ContactlessAtr(kIsoDepHistorical);
  short_atr.erase(short_atr.end() - 2);
  Check(ParseAtr(short_atr).type == CardType::kNotContactless, "length mismatch");
  Check(ParseAtr(kContactAtr).type == CardType::kNotContactless, "contact ATR");
  Check(ParseAtr({}).type == CardType::kNotContactless, "empty ATR");

  AtrInfo calypso = ParseAtr(CalypsoAtr());
  Check(calypso.type == CardType::kCalypso, "Calypso ATR");
  Check(calypso.historical.empty(), "Calypso historical bytes are not passed as ISO-DEP's");
  Bytes calypso_short = CalypsoAtr();
  calypso_short.pop_back();
  Check(ParseAtr(calypso_short).type == CardType::kNotContactless, "Calypso ATR length");
  Bytes calypso_tlv = CalypsoAtr();
  calypso_tlv[5] = 0x59;  // tag 5 with nine bytes: the TLV objects no longer fill the bytes
  Check(ParseAtr(calypso_tlv).type == CardType::kNotContactless, "Calypso TLV must be exact");
  Bytes other_tlv = CalypsoAtr();
  other_tlv[5] = 0x4A;  // tag 4 with ten bytes: not Calypso startup information
  Check(ParseAtr(other_tlv).type == CardType::kNotContactless, "first TLV must be tag 5");
  Bytes inverse = CalypsoAtr();
  inverse[0] = 0x3F;
  Check(ParseAtr(inverse).type == CardType::kNotContactless, "inverse convention not taken");
}

void Apdus() {
  Check(ClassifyApdu({0x00, 0xA4, 0x04}) == ApduCase::kInvalid, "too short");
  Check(ClassifyApdu({0x00, 0x84, 0x00, 0x00}) == ApduCase::kCase1, "case 1");
  Check(ClassifyApdu({0x00, 0xB0, 0x00, 0x00, 0x10}) == ApduCase::kCase2, "case 2");
  Check(ClassifyApdu({0x00, 0xD6, 0x00, 0x00, 0x01, 0xAA}) == ApduCase::kCase3, "case 3");
  Check(ClassifyApdu({0x00, 0xA4, 0x04, 0x00, 0x01, 0xAA, 0x00}) == ApduCase::kCase4, "case 4");
  Check(ClassifyApdu({0x00, 0xB0, 0x00, 0x00, 0x00, 0x01, 0x00}) == ApduCase::kExtendedOrInvalid,
        "extended");
  Check(ClassifyApdu({0x00, 0xA4, 0x04, 0x00, 0x02, 0xAA}) == ApduCase::kExtendedOrInvalid,
        "Lc mismatch");
}

void NoReaders() {
  FakeBackend fake;
  TagReader reader(fake);
  std::vector<std::string> list;
  Check(reader.ContactlessReaders(&list) == kScardSuccess && list.empty(), "no readers: none");
  Tag tag;
  Check(reader.NextTag(20, &tag) == kScardNoReadersAvailable, "no readers: no tag");
  Check(fake.connects.empty(), "no readers: no connect");

  // Windows stops the Smart Card service while the PC has no reader, so no
  // context can be established: that is no reader, not a failure.
  fake.readers.push_back(Reader(kContacted));
  std::vector<Observation> seen;
  for (const int32_t stopped : {kScardNoService, kScardServiceStopped, kScardNoReadersAvailable}) {
    fake.list_error = stopped;
    list.assign(1, "stale");
    Check(reader.ContactlessReaders(&list) == kScardSuccess && list.empty(),
          "service not running: no readers");
    Check(ContactlessReadersOf(fake, Marked(kContacted)) == 0,
          "service not running: none even with a marked reader");
    Check(ObserveReaders(fake, Marked(kContacted), &seen) == kScardSuccess && seen.empty(),
          "service not running: nothing observed");
  }
  // Any other failure is reported as it was returned.
  fake.list_error = static_cast<int32_t>(0x00000005);
  Check(reader.ContactlessReaders(&list) == static_cast<int32_t>(0x00000005) && list.empty(),
        "listing failure: reported");
  Check(ObserveReaders(fake, Marked(kContacted), &seen) == static_cast<int32_t>(0x00000005),
        "listing failure: reported by observation");
  Check(fake.connects.empty(), "service not running: no connect");
}

void UnmarkedReaderIsNotNfc() {
  FakeBackend fake;
  fake.readers.push_back(Reader(kContacted));
  fake.Insert(kContacted, CalypsoCard());  // even with a contactless-looking card on it
  TagReader reader(fake);
  std::vector<std::string> list;
  Check(reader.ContactlessReaders(&list) == kScardSuccess && list.empty(),
        "unmarked reader: not NFC");
  Tag tag;
  Check(reader.NextTag(30, &tag) == kScardNoReadersAvailable, "unmarked reader: no tag");
  Check(fake.connects.empty() && fake.transmitted.empty(), "unmarked reader: never connected");

  std::vector<Observation> seen;
  Check(ObserveReaders(fake, ReaderPolicy{}, &seen) == kScardSuccess && seen.size() == 1,
        "observe");
  Check(seen[0].reader_class == ReaderClass::kUnknown && !seen[0].name_hint,
        "observation: unknown reader");
  Check((seen[0].state & kStatePresent) && seen[0].card == CardType::kCalypso &&
            seen[0].atr_length == CalypsoAtr().size(),
        "observation: card type from the reported ATR");
  Check(fake.connects.empty(), "observing connects to nothing");
  Check(ObserveReaders(fake, Marked(kContacted), &seen) == kScardSuccess &&
            seen[0].reader_class == ReaderClass::kNfc,
        "observation follows the marking");
}

void DiscoveryAndTransceive() {
  FakeBackend fake;
  fake.readers.push_back(Reader(kContacted));
  fake.readers.push_back(Reader(kContactless));
  fake.Insert(kContacted, Card(kContactAtr));
  fake.Insert(kContactless, IsoDepCard());
  {
    TagReader unmarked(fake);
    std::vector<std::string> none;
    Check(unmarked.ContactlessReaders(&none) == kScardSuccess && none.empty(),
          "a contactless name without a marking is not listed");
    std::vector<Observation> seen;
    Check(ObserveReaders(fake, ReaderPolicy{}, &seen) == kScardSuccess && seen.size() == 2 &&
              seen[1].reader == kContactless && seen[1].name_hint &&
              seen[1].reader_class == ReaderClass::kUnknown,
          "observation: the name hint is shown, the reader is not NFC");
  }
  TagReader reader(fake, Marked(kContactless));
  std::vector<std::string> list;
  Check(reader.ContactlessReaders(&list) == kScardSuccess && list.size() == 1 &&
            list[0] == kContactless,
        "only the marked reader is listed");
  Check(fake.connects.empty(), "listing readers connects to nothing");

  Tag tag;
  Check(reader.NextTag(200, &tag) == kScardSuccess, "tag discovered");
  Check(tag.serial == 1 && tag.reader == kContactless, "tag reader");
  Check(tag.id == kUid, "tag id from GET DATA");
  Check(tag.protocol == Protocol::kT1, "ISO-DEP tag over T=1");
  Check(tag.atr.type == CardType::kIso14443_4 && tag.atr.historical == kIsoDepHistorical,
        "tag ATR");
  Check(fake.connects.size() == 1 && fake.connects[0] == kContactless,
        "only the contactless reader was connected");
  Check(fake.transmitted.size() == 1 &&
            fake.transmitted[0].second == Bytes(std::begin(kGetUid), std::end(kGetUid)),
        "discovery sends only GET DATA UID");

  const Bytes select = {0x00, 0xA4, 0x04, 0x00, 0x05, 0xA0, 0x00, 0x00, 0x00, 0x01, 0x00};
  Bytes response;
  Check(reader.Transceive(tag, select, &response) == kScardSuccess, "transceive");
  Bytes expected = select;
  expected.push_back(0x90);
  expected.push_back(0x00);
  Check(response == expected, "command and answer pass unchanged");
  Check(fake.transmitted.back().second == select, "the application's command reached the card");

  const size_t sent = fake.transmitted.size();
  Check(reader.Transceive(tag, {0xFF, 0x00, 0x00, 0x00, 0x02, 0xD4, 0x02}, &response) ==
            kScardInvalidParameter,
        "reader-class APDU refused");
  Check(reader.Transceive(tag, {}, &response) == kScardInvalidParameter, "empty APDU refused");
  Check(reader.Transceive(tag, Bytes(kMaxTransceiveLength + 1, 0x00), &response) ==
            kScardInvalidParameter,
        "oversized APDU refused");
  Check(reader.Transceive(tag, Bytes(kMaxTransceiveLength, 0x00), &response) == kScardSuccess,
        "maximum APDU accepted");
  Check(fake.transmitted.size() == sent + 1, "refused APDUs never reach the reader");
  Check(reader.Present(tag) == kScardSuccess, "tag present");

  const CardHandle card = tag.card;
  reader.Release(&tag);
  Check(tag.card == 0 && tag.serial == 0, "release clears the tag");
  Check(!fake.disconnects.empty() && fake.disconnects.back() == std::make_pair(card, true),
        "release resets the card");
  Check(reader.Transceive(tag, select, &response) == kScardInvalidParameter,
        "released tag refuses transceive");

  Tag again;
  Check(reader.NextTag(30, &again) == kScardTimeout, "same card is not delivered twice");
  fake.Remove(kContactless);
  Check(reader.NextTag(30, &again) == kScardTimeout, "removed card: nothing to deliver");
  fake.Insert(kContactless, IsoDepCard());
  Check(reader.NextTag(200, &again) == kScardSuccess && again.serial == 2,
        "re-presented card is a new tag");
  fake.Remove(kContactless);
  Check(reader.Transceive(again, select, &response) == kScardRemovedCard, "lost tag");
  Check(reader.Present(again) == kScardRemovedCard, "lost tag not present");
  reader.Release(&again);
  Check(fake.TransmittedTo(kContacted) == 0, "nothing ever sent to the contact slot");
}

void CalypsoOverT0() {
  FakeBackend fake;
  fake.readers.push_back(Reader(kContacted));  // the PC's NFC reader, misleadingly named
  FakeCard card = CalypsoCard();
  for (int i = 0; i < 300; ++i) card.t0_answer.push_back(static_cast<uint8_t>(i));
  card.chunk = 200;  // answered in two GET RESPONSE exchanges
  fake.Insert(kContacted, card);
  TagReader reader(fake, Marked(kContacted));
  Tag tag;
  Check(reader.NextTag(200, &tag) == kScardSuccess, "Calypso card on a marked reader is a tag");
  Check(tag.atr.type == CardType::kCalypso && tag.protocol == Protocol::kT0, "Calypso over T=0");
  Check(tag.id.empty(), "a Calypso tag has no id");
  Check(fake.transmitted.empty(), "discovery sends a Calypso card nothing (no class FF command)");

  // Case 4: SELECT by AID with Le. Over T=0 it goes out without Le; the answer
  // comes back through GET RESPONSE and is returned whole.
  const Bytes select = {0x00, 0xA4, 0x04, 0x00, 0x03, 0xA0, 0x00, 0x01, 0x00};
  Bytes response;
  fake.transmitted.clear();
  Check(reader.Transceive(tag, select, &response) == kScardSuccess, "case 4 over T=0");
  Bytes expected = card.t0_answer;
  expected.push_back(0x90);
  expected.push_back(0x00);
  Check(response == expected, "case 4 answer assembled from GET RESPONSE");
  Check(!fake.transmitted.empty() &&
            fake.transmitted[0].second == Bytes(select.begin(), select.end() - 1),
        "case 4 TPDU carries no Le");
  Check(fake.transmitted.size() == 3 && fake.transmitted[1].second ==
            Bytes({0x00, 0xC0, 0x00, 0x00, 0xC8}),
        "GET RESPONSE asks for the announced length");

  // GET RESPONSE keeps the command's class (Calypso rev 1 uses CLA 94).
  fake.transmitted.clear();
  Bytes select94 = select;
  select94[0] = 0x94;
  Check(reader.Transceive(tag, select94, &response) == kScardSuccess && response == expected,
        "case 4 in class 94");
  Check(fake.transmitted.size() >= 2 && fake.transmitted[1].second[0] == 0x94,
        "GET RESPONSE in the command's class");

  // Case 2 with a wrong Le: the card names the length (6Cxx) and the command is
  // sent again with it.
  fake.transmitted.clear();
  Check(reader.Transceive(tag, {0x00, 0xB0, 0x00, 0x00, 0x10}, &response) == kScardSuccess,
        "case 2 over T=0");
  Check(response == Bytes({0xAB, 0xAB, 0xAB, 0xAB, 0x90, 0x00}), "6Cxx answered with the right Le");
  Check(fake.transmitted.size() == 2 && fake.transmitted[1].second[4] == 0x04,
        "case 2 re-sent with the card's length");

  // A SELECT by AID without Le (what the Rav-Kav app sends) against a reader
  // that answers it with the status word alone and keeps the FCI for GET
  // RESPONSE: the FCI is fetched (GET RESPONSE Le 00 -> 6Cxx -> GET RESPONSE
  // with that length), as Android's IsoDep returns it with the SELECT.
  {
    FakeBackend contactless;
    contactless.readers.push_back(Reader(kContacted));
    FakeCard fci_card = CalypsoCard();
    for (int i = 0; i < 36; ++i) fci_card.t0_answer.push_back(static_cast<uint8_t>(0x30 + i));
    fci_card.select_holds_fci = true;
    contactless.Insert(kContacted, fci_card);
    TagReader fci_reader(contactless, Marked(kContacted));
    Tag fci_tag;
    Check(fci_reader.NextTag(200, &fci_tag) == kScardSuccess, "select-needs-Le card is a tag");
    const Bytes select3 = {0x00, 0xA4, 0x04, 0x00, 0x03, 0xA0, 0x00, 0x01};
    Bytes fci;
    Check(fci_reader.Transceive(fci_tag, select3, &fci) == kScardSuccess, "case 3 SELECT");
    Bytes fci_expected = fci_card.t0_answer;
    fci_expected.push_back(0x90);
    fci_expected.push_back(0x00);
    Check(fci == fci_expected, "case 3 SELECT returns the FCI fetched with GET RESPONSE");
    Check(contactless.transmitted.size() == 3 && contactless.transmitted[0].second == select3 &&
              contactless.transmitted[1].second == Bytes({0x00, 0xC0, 0x00, 0x00, 0x00}) &&
              contactless.transmitted[2].second == Bytes({0x00, 0xC0, 0x00, 0x00, 0x24}),
          "the SELECT is followed by GET RESPONSE Le 00 and GET RESPONSE with the length 6Cxx names");
    // Case 4 (Le = 00 on the SELECT) goes out without Le and gets the same FCI;
    // the GET RESPONSE keeps the command's class.
    contactless.transmitted.clear();
    Bytes select4 = select3;
    select4[0] = 0x94;
    select4.push_back(0x00);
    Check(fci_reader.Transceive(fci_tag, select4, &fci) == kScardSuccess && fci == fci_expected &&
              contactless.transmitted.size() == 3 && contactless.transmitted[1].second[0] == 0x94,
          "case 4 SELECT returns the FCI, GET RESPONSE in the command's class");
    // A SELECT that asks for no FCI (P2 = 0C) is not followed by GET RESPONSE.
    contactless.transmitted.clear();
    Bytes select_no_fci = select3;
    select_no_fci[3] = 0x0C;
    Check(fci_reader.Transceive(fci_tag, select_no_fci, &fci) == kScardSuccess &&
              fci == Bytes({0x90, 0x00}) && contactless.transmitted.size() == 1,
          "a SELECT with P2 = 0C is sent once");
    // Other case 3 commands, and a card without an FCI, are not followed up.
    contactless.transmitted.clear();
    contactless.transmitted.clear();
    Check(fci_reader.Transceive(fci_tag, {0x00, 0x20, 0x00, 0x00, 0x01, 0x00}, &fci) ==
                  kScardSuccess && fci == Bytes({0x90, 0x00}) && contactless.transmitted.size() == 1,
          "other case 3 commands are sent once");
  }
  {
    FakeBackend bare;
    bare.readers.push_back(Reader(kContacted));
    bare.Insert(kContacted, CalypsoCard());  // answers 9000 and nothing else
    TagReader bare_reader(bare, Marked(kContacted));
    Tag bare_tag;
    Check(bare_reader.NextTag(200, &bare_tag) == kScardSuccess, "bare card is a tag");
    Bytes bare_answer;
    Check(bare_reader.Transceive(bare_tag, {0x00, 0xA4, 0x04, 0x00, 0x02, 0x3F, 0x00}, &bare_answer) ==
                  kScardSuccess && bare_answer == Bytes({0x90, 0x00}),
          "a SELECT answered 9000 with and without Le stays 9000");
  }

  // Case 3 and case 1 pass as TPDUs; extended APDUs cannot travel over T=0.
  Check(reader.Transceive(tag, {0x00, 0x20, 0x00, 0x00, 0x01, 0x00}, &response) == kScardSuccess &&
            response == Bytes({0x90, 0x00}),
        "case 3 over T=0");
  fake.transmitted.clear();
  Check(reader.Transceive(tag, {0x00, 0x84, 0x00, 0x00}, &response) == kScardSuccess &&
            fake.transmitted.size() == 1 && fake.transmitted[0].second.size() == 5,
        "case 1 gets P3 = 0");
  const size_t sent = fake.transmitted.size();
  Check(reader.Transceive(tag, {0x00, 0xB0, 0x00, 0x00, 0x00, 0x01, 0x00}, &response) ==
            kScardInvalidParameter,
        "extended APDU refused over T=0");
  Check(reader.Transceive(tag, {0xFF, 0xCA, 0x00, 0x00, 0x00}, &response) ==
            kScardInvalidParameter,
        "reader class refused over T=0");
  Check(fake.transmitted.size() == sent, "refused T=0 APDUs never reach the reader");
  reader.Release(&tag);
}

// Other clients of the Smart Card service (certificate propagation, a vendor's
// security services) keep shared connections to the card: the reader is INUSE.
// A T=0 answer shorter than a status word, at any step of an APDU's exchanges:
// a failed exchange, with no answer made up (and no length_error thrown).
void ShortT0Answers() {
  const Bytes select = {0x00, 0xA4, 0x04, 0x00, 0x03, 0xA0, 0x00, 0x01, 0x00};  // case 4
  const Bytes select_no_le = {0x00, 0xA4, 0x04, 0x00, 0x03, 0xA0, 0x00, 0x01};   // case 3
  const Bytes read_binary = {0x00, 0xB0, 0x00, 0x00, 0x10};                      // case 2
  const Bytes case1 = {0x00, 0x70, 0x00, 0x00};
  struct Step {
    const Bytes* command;
    size_t short_after;  // which exchange loses its answer
    bool holds_fci;
    const char* what;
  };
  const Step steps[] = {
      {&case1, 0, false, "case 1: short answer"},
      {&select_no_le, 0, false, "case 3: short answer"},
      {&read_binary, 0, false, "case 2: short answer"},
      {&read_binary, 1, false, "case 2: short answer to the 6Cxx repeat"},
      {&select, 0, false, "case 4: short answer"},
      {&select, 1, false, "case 4: short answer to GET RESPONSE"},
      {&select, 2, false, "case 4: short answer to the second GET RESPONSE"},
  };
  for (const Bytes& lost : {Bytes(), Bytes({0x90})}) {
    for (const Step& step : steps) {
      FakeBackend fake;
      fake.readers.push_back(Reader(kContacted));
      FakeCard card = CalypsoCard();
      for (int i = 0; i < 300; ++i) card.t0_answer.push_back(static_cast<uint8_t>(i));
      card.chunk = 200;
      card.short_after = step.short_after;
      card.short_answer = lost;
      fake.Insert(kContacted, card);
      TagReader reader(fake, Marked(kContacted));
      Tag tag;
      Check(reader.NextTag(200, &tag) == kScardSuccess, "short answer: tag");
      Bytes response = {0x01};
      Check(reader.Transceive(tag, *step.command, &response) == kScardCommDataLost &&
                response.empty(),
            step.what);
      Check(fake.transmitted.size() == step.short_after + 1, "short answer: nothing sent after it");
      reader.Release(&tag);
    }
  }
  // The GET RESPONSE Gesher adds after a SELECT answered with a bare 9000 only
  // reads: when its answer is lost, the SELECT's own 9000 is returned.
  for (const Bytes& lost : {Bytes(), Bytes({0x90})}) {
    FakeBackend fake;
    fake.readers.push_back(Reader(kContacted));
    FakeCard card = CalypsoCard();
    for (int i = 0; i < 36; ++i) card.t0_answer.push_back(static_cast<uint8_t>(i));
    card.select_holds_fci = true;
    card.short_after = 1;
    card.short_answer = lost;
    fake.Insert(kContacted, card);
    TagReader reader(fake, Marked(kContacted));
    Tag tag;
    Check(reader.NextTag(200, &tag) == kScardSuccess, "short FCI: tag");
    Bytes response;
    Check(reader.Transceive(tag, select_no_le, &response) == kScardSuccess &&
              response == Bytes({0x90, 0x00}),
          "short answer to the added GET RESPONSE: the SELECT's 9000 as the card gave it");
    reader.Release(&tag);
  }
}

void SharedCoexistence() {
  FakeCard card = CalypsoCard();
  for (int i = 0; i < 300; ++i) card.t0_answer.push_back(static_cast<uint8_t>(i));
  card.chunk = 200;
  {
    FakeBackend fake;
    fake.readers.push_back(Reader(kContacted));
    fake.Insert(kContacted, card);
    fake.Find(kContacted)->other_clients = 2;
    TagReader reader(fake, Marked(kContacted));
    Tag tag;
    Check(reader.NextTag(150, &tag) == kScardTimeout, "exclusive: no tag while others use the card");
    Check(!fake.connects.empty() && fake.transmitted.empty(),
          "exclusive: refused connections send nothing");
  }
  FakeBackend fake;
  fake.readers.push_back(Reader(kContacted));
  fake.Insert(kContacted, card);
  fake.Find(kContacted)->other_clients = 2;
  TagReader reader(fake, Marked(kContacted), Share::kShared);
  Tag tag;
  Check(reader.NextTag(200, &tag) == kScardSuccess, "shared: tag beside other clients");
  Check(tag.share == Share::kShared && fake.shares.size() == 1 && fake.shares[0] == Share::kShared,
        "shared: connected shared");
  Check(fake.transactions == 0 && fake.transmitted.empty(),
        "shared: a Calypso card is sent nothing at discovery");

  const Bytes select = {0x00, 0xA4, 0x04, 0x00, 0x03, 0xA0, 0x00, 0x01, 0x00};
  Bytes response;
  fake.transmitted.clear();
  Check(reader.Transceive(tag, select, &response) == kScardSuccess && response.size() == 302,
        "shared: case 4 over T=0");
  Check(fake.transmitted.size() == 3 && fake.transactions == 1,
        "shared: the APDU and its GET RESPONSE exchanges share one transaction");
  Check(fake.outside_transaction == 0 && fake.transaction_errors == 0,
        "shared: no command outside a transaction, transactions balanced");

  fake.begin_error = kScardTimeout;
  const size_t sent = fake.transmitted.size();
  Check(reader.Transceive(tag, select, &response) == kScardTimeout,
        "shared: a failed transaction fails the transceive");
  Check(fake.transmitted.size() == sent, "shared: nothing sent without a transaction");
  fake.begin_error = kScardSuccess;

  const CardHandle handle = tag.card;
  reader.Release(&tag);
  Check(!fake.disconnects.empty() && fake.disconnects.back() == std::make_pair(handle, false),
        "shared: released without a reset");
  Check(fake.transaction_errors == 0, "shared: no transaction left open");
}

// Exclusive first, shared only when another client holds a shared connection.
void SharedFallback() {
  {
    FakeBackend fake;
    fake.readers.push_back(Reader(kContacted));
    fake.Insert(kContacted, CalypsoCard());
    fake.Find(kContacted)->other_clients = 1;
    TagReader reader(fake, Marked(kContacted), Share::kExclusive, true);
    Tag tag;
    Check(reader.NextTag(200, &tag) == kScardSuccess, "fallback: tag beside another client");
    Check(fake.shares.size() == 2 && fake.shares[0] == Share::kExclusive &&
              fake.shares[1] == Share::kShared,
          "fallback: exclusive tried first, then shared");
    Check(tag.share == Share::kShared, "fallback: the tag says it is shared");
    Check(fake.transactions == 0 && fake.transmitted.empty(),
          "fallback: a Calypso card is sent nothing at discovery");
    const Bytes select = {0x00, 0xA4, 0x04, 0x00, 0x03, 0xA0, 0x00, 0x01};
    Bytes response;
    Check(reader.Transceive(tag, select, &response) == kScardSuccess &&
              fake.outside_transaction == 0 && fake.transaction_errors == 0,
          "fallback: transceive inside a transaction");
    const CardHandle handle = tag.card;
    reader.Release(&tag);
    Check(!fake.disconnects.empty() && fake.disconnects.back() == std::make_pair(handle, false),
          "fallback: a shared card is not reset on release");
  }
  {
    FakeBackend fake;
    fake.readers.push_back(Reader(kContacted));
    fake.Insert(kContacted, CalypsoCard());
    TagReader reader(fake, Marked(kContacted), Share::kExclusive, true);
    Tag tag;
    Check(reader.NextTag(200, &tag) == kScardSuccess && tag.share == Share::kExclusive &&
              fake.shares.size() == 1,
          "fallback: exclusive when no other client uses the card");
    const CardHandle handle = tag.card;
    reader.Release(&tag);
    Check(!fake.disconnects.empty() && fake.disconnects.back() == std::make_pair(handle, true),
          "fallback: an exclusive card is reset on release");
  }
  {
    FakeBackend fake;
    fake.readers.push_back(Reader(kContacted));
    fake.Insert(kContacted, CalypsoCard());
    fake.Find(kContacted)->other_clients = 1;
    TagReader reader(fake, Marked(kContacted), Share::kShared, true);
    Tag tag;
    Check(reader.NextTag(200, &tag) == kScardSuccess && fake.shares.size() == 1 &&
              fake.shares[0] == Share::kShared,
          "fallback: ignored for a shared reader");
    reader.Release(&tag);
  }
}

void NonDeliverableCards() {
  FakeBackend fake;
  fake.readers.push_back(Reader(kContactless));
  fake.Insert(kContactless, Card(ContactlessAtr(kStorageHistorical)));
  TagReader reader(fake, Marked(kContactless));
  Tag tag;
  Check(reader.NextTag(40, &tag) == kScardTimeout, "storage card is not an IsoDep tag");
  Check(fake.connects.empty(), "storage card never connected");

  fake.Insert(kContactless, Card(kContactAtr));
  Check(reader.NextTag(40, &tag) == kScardTimeout, "contact ATR in a contactless reader");
  Check(fake.connects.empty(), "contact-ATR card never connected");

  FakeCard mute = IsoDepCard();
  mute.connect_error = kScardUnresponsiveCard;
  fake.Insert(kContactless, mute);
  Check(reader.NextTag(40, &tag) == kScardTimeout, "unresponsive card is not a tag");
  Check(fake.connects.size() == 1, "unresponsive card powered once");
  Check(fake.transmitted.empty(), "nothing sent to cards that are not tags");
}

void UidUnavailableAndRetry() {
  FakeBackend fake;
  fake.readers.push_back(Reader(kContactless));
  FakeCard card = IsoDepCard();
  card.uid_answer = {0x6A, 0x81};
  card.sharing_violations = 2;
  fake.Insert(kContactless, card);
  TagReader reader(fake, Marked(kContactless));
  Tag tag;
  Check(reader.NextTag(1000, &tag) == kScardSuccess, "tag after sharing violations");
  Check(tag.id.empty(), "no id when the reader does not answer GET DATA");
  Check(fake.connects.size() == 3, "connect retried while another process held the card");
  reader.Release(&tag);
}

void ReaderArrivalAndCancel() {
  FakeBackend fake;
  TagReader reader(fake, Marked(kContactless));
  Tag tag;
  Check(reader.NextTag(20, &tag) == kScardNoReadersAvailable, "before arrival");
  fake.readers.push_back(Reader(kContactless));
  fake.Insert(kContactless, IsoDepCard());
  Check(reader.NextTag(200, &tag) == kScardSuccess, "reader arrival is noticed");
  reader.Release(&tag);
  fake.readers.clear();
  Check(reader.NextTag(30, &tag) == kScardNoReadersAvailable, "reader removal is noticed");
  fake.readers.push_back(Reader(kContactless));
  fake.Insert(kContactless, IsoDepCard());
  Check(reader.NextTag(200, &tag) == kScardSuccess && tag.serial == 2,
        "a returning reader's card is a new tag");
  reader.Release(&tag);
  reader.Cancel();
  Check(reader.NextTag(1000, &tag) == kScardCancelled, "cancel ends the wait");
}

}  // namespace

int main() {
  ReaderNames();
  Atrs();
  Apdus();
  NoReaders();
  UnmarkedReaderIsNotNfc();
  DiscoveryAndTransceive();
  CalypsoOverT0();
  ShortT0Answers();
  SharedCoexistence();
  SharedFallback();
  NonDeliverableCards();
  UidUnavailableAndRetry();
  ReaderArrivalAndCancel();
  if (g_failures != 0) {
    fprintf(stderr, "nfc_reader_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
  }
  printf("nfc_reader_test all passed: %d checks\n", g_checks);
  return 0;
}
