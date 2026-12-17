// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Manual probe of the production PC/SC backend (compat/devices/nfc/pcsc_win.cc)
// on a real PC, for docs/decisions/0099-nfc-reader-mode-over-pcsc.md.
//
//   nfc_reader_probe [--reader-is-nfc NAME]
//       Lists readers, how Gesher classifies each, and what the Smart Card
//       service reports for a present card (state, card type from its ATR, ATR
//       length) through SCardGetStatusChange. Connects to nothing.
//   nfc_reader_probe --tag SECONDS [--reader-is-nfc NAME] [--shared] [--select-aid HEX]
//       Waits for one tag through the same TagReader the runtime uses, then
//       optionally sends one SELECT by AID (00 A4 04 00 Lc AID 00).
//       --shared connects in SCARD_SHARE_SHARED beside the Smart Card
//       service's other clients, runs each command sequence in a transaction
//       and releases the card without a reset; the default is exclusive.
//
// --reader-is-nfc marks one reader as the PC's NFC reader, as the user's
// "+NAME" line in the nfc-readers file does (ADR 0099); the probe does not read
// that file, so without the option no reader is NFC, whatever its name (the
// name hint is printed for the user only). The tag mode stops before connecting
// when another process uses the reader (holds it exclusively, or at all without
// --shared) or the card is not one Gesher delivers. It makes at most one
// SCardConnect: a failed connection is not retried. It
// prints the commands it sent and the status words returned, never the UID,
// the ATR or response data. It sends nothing but GET DATA (UID, answered by the
// reader), the optional read-only SELECT and the GET RESPONSE exchanges T=0
// needs to carry that SELECT's answer, and accepts no arbitrary APDU. The card
// is reset when the probe releases it.

#include "nfc/nfc_reader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

using namespace gesher::devices::nfc;

namespace {

const char* TypeName(CardType type) {
  switch (type) {
    case CardType::kIso14443_4: return "ISO/IEC 14443-4 (IsoDep)";
    case CardType::kStorage: return "storage";
    case CardType::kCalypso: return "Calypso (T=0 ATR)";
    default: return "not a contactless-card ATR";
  }
}

std::string States(uint32_t state) {
  std::string out;
  const struct { uint32_t bit; const char* name; } names[] = {
      {kStateUnknown, "UNKNOWN"}, {kStateUnavailable, "UNAVAILABLE"}, {kStateEmpty, "EMPTY"},
      {kStatePresent, "PRESENT"}, {kStateExclusive, "EXCLUSIVE"}, {kStateInUse, "INUSE"},
      {kStateMute, "MUTE"}};
  for (const auto& entry : names) {
    if (state & entry.bit) out += std::string(out.empty() ? "" : "|") + entry.name;
  }
  return out.empty() ? "-" : out;
}

// Records each command the probe's TagReader sends and the status word that
// came back (never the answer's data).
class Recorder final : public Backend {
 public:
  explicit Recorder(Backend& real) : real_(real) {}
  int32_t ListReaders(std::vector<std::string>* readers) override {
    return real_.ListReaders(readers);
  }
  int32_t WaitForChange(std::vector<ReaderState>* states, uint32_t timeout_ms) override {
    return real_.WaitForChange(states, timeout_ms);
  }
  void Cancel() override { real_.Cancel(); }
  int32_t Connect(const std::string& reader, Share share, CardHandle* card,
                  std::vector<uint8_t>* atr, Protocol* protocol) override {
    if (connects_++ > 0) return kScardCancelled;  // one attempt only, never retried
    const int32_t rc = real_.Connect(reader, share, card, atr, protocol);
    printf("  SCardConnect(%s, T=0|T=1): 0x%08x", share == Share::kShared ? "shared" : "exclusive",
           static_cast<unsigned>(rc));
    if (rc == kScardSuccess) {
      printf(", protocol T=%d, ATR %zu bytes", *protocol == Protocol::kT0 ? 0 : 1, atr->size());
    }
    printf("\n");
    return rc;
  }
  int32_t Transmit(CardHandle card, Protocol protocol, const std::vector<uint8_t>& command,
                   std::vector<uint8_t>* response) override {
    const int32_t rc = real_.Transmit(card, protocol, command, response);
    printf("  sent");
    for (uint8_t byte : command) printf(" %02X", byte);
    printf(" -> 0x%08x", static_cast<unsigned>(rc));
    if (rc == kScardSuccess && response->size() >= 2) {
      printf(", SW %02X%02X, %zu data bytes", (*response)[response->size() - 2], response->back(),
             response->size() - 2);
    }
    printf("\n");
    return rc;
  }
  int32_t BeginTransaction(CardHandle card) override {
    const int32_t rc = real_.BeginTransaction(card);
    printf("  SCardBeginTransaction: 0x%08x\n", static_cast<unsigned>(rc));
    return rc;
  }
  void EndTransaction(CardHandle card) override {
    printf("  SCardEndTransaction(leave)\n");
    real_.EndTransaction(card);
  }
  int32_t Status(CardHandle card) override {
    const int32_t rc = real_.Status(card);
    printf("  SCardStatus: 0x%08x\n", static_cast<unsigned>(rc));
    return rc;
  }
  void Disconnect(CardHandle card, bool reset) override {
    printf("  SCardDisconnect(%s)\n", reset ? "reset" : "leave");
    real_.Disconnect(card, reset);
  }

 private:
  Backend& real_;
  int connects_ = 0;
};

int Observe(const ReaderPolicy& policy, std::vector<Observation>* seen) {
  const int32_t rc = ObserveReaders(WinScardBackend(), policy, seen);
  printf("observe (SCardListReaders + SCardGetStatusChange): 0x%08x\n", static_cast<unsigned>(rc));
  if (rc != kScardSuccess) return 1;
  int nfc = 0;
  for (const Observation& o : *seen) {
    nfc += o.reader_class == ReaderClass::kNfc;
    printf("reader: %s\n  class: %s (name hint: %s)\n  state: %s\n", o.reader.c_str(),
           o.reader_class == ReaderClass::kNfc ? "NFC (marked)" : "not marked as NFC",
           o.name_hint ? "yes" : "no", States(o.state).c_str());
    if (o.state & kStatePresent) {
      printf("  card: %s, ATR %zu bytes\n", TypeName(o.card), o.atr_length);
    }
  }
  printf("readers: %zu, NFC: %d, adapter would be %s\n", seen->size(), nfc,
         nfc > 0 ? "present" : "absent");
  return 0;
}

bool ParseHex(const char* text, std::vector<uint8_t>* out) {
  const size_t length = strlen(text);
  if (length == 0 || length % 2 != 0 || length / 2 > 16 || length / 2 < 5) return false;
  for (size_t i = 0; i < length; i += 2) {
    char pair[3] = {text[i], text[i + 1], 0};
    char* end = nullptr;
    const unsigned long value = strtoul(pair, &end, 16);
    if (end != pair + 2) return false;
    out->push_back(static_cast<uint8_t>(value));
  }
  return true;
}

// CLA of the SELECT sent by --select-aid. Calypso cards (the Israeli public-transport card
// among them) answer 6D00 to the ISO 7816 class 00 and take the Calypso class 94.
uint8_t g_select_cla = 0x00;

// --fci-experiment: after the tag is delivered, sends the read-only commands
// that decide how a Calypso SELECT's FCI can reach the application over T=0.
// Each exchange the TagReader makes on the wire is printed by the Recorder
// (command bytes, return code, status word, data length; never the data).
bool g_fci_experiment = false;

void FciExperiment(TagReader& reader, const Tag& tag, const std::vector<uint8_t>& aid) {
  const auto run = [&](const char* label, const std::vector<uint8_t>& command) {
    std::vector<uint8_t> response;
    printf("[%s]\n", label);
    const int32_t rc = reader.Transceive(tag, command, &response);
    printf("  => IsoDep answer: 0x%08x", static_cast<unsigned>(rc));
    if (rc == kScardSuccess && response.size() >= 2) {
      printf(", SW %02X%02X, %zu data bytes", response[response.size() - 2], response.back(),
             response.size() - 2);
    }
    printf("\n");
  };
  std::vector<uint8_t> select = {0x00, 0xA4, 0x04, 0x00, static_cast<uint8_t>(aid.size())};
  select.insert(select.end(), aid.begin(), aid.end());
  run("A: SELECT by AID without Le, as the Rav-Kav app sends it", select);
  run("B: GET RESPONSE after A (Le 00)", {0x00, 0xC0, 0x00, 0x00, 0x00});
  std::vector<uint8_t> select94 = select;
  select94[0] = 0x94;
  run("C: the same SELECT in the Calypso class 94", select94);
  run("D: GET RESPONSE after C (class 94, Le 00)", {0x94, 0xC0, 0x00, 0x00, 0x00});
}

int ReadTag(unsigned seconds, const ReaderPolicy& policy, Share share, const char* aid_hex) {
  std::vector<uint8_t> aid;
  if (aid_hex != nullptr && !ParseHex(aid_hex, &aid)) {
    fprintf(stderr, "--select-aid takes 5 to 16 bytes of hex\n");
    return 2;
  }
  std::vector<Observation> seen;
  if (Observe(policy, &seen) != 0) return 1;
  bool ready = false;
  for (const Observation& o : seen) {
    if (o.reader_class != ReaderClass::kNfc || !(o.state & kStatePresent)) continue;
    if ((o.state & kStateExclusive) || (share == Share::kExclusive && (o.state & kStateInUse))) {
      printf("STOP: %s is in use by another process%s. Nothing was connected.\n",
             o.reader.c_str(), (o.state & kStateExclusive) ? " exclusively" :
                                   " (--shared would connect beside it)");
      return 3;
    }
    if (o.card != CardType::kIso14443_4 && o.card != CardType::kCalypso) {
      printf("STOP: the card on %s is not one Gesher delivers as a tag. Nothing was "
             "connected.\n", o.reader.c_str());
      return 3;
    }
    ready = true;
  }
  if (!ready) {
    printf("STOP: no card on an NFC reader. Nothing was connected.\n");
    return 3;
  }
  Recorder recorder(WinScardBackend());
  TagReader reader(recorder, policy, share);
  Tag tag;
  const int32_t rc = reader.NextTag(seconds * 1000u, &tag);
  printf("NextTag: 0x%08x\n", static_cast<unsigned>(rc));
  if (rc != kScardSuccess) return 1;
  printf("tag: type %s, T=%d, %s, id %zu bytes\n", TypeName(tag.atr.type),
         tag.protocol == Protocol::kT0 ? 0 : 1,
         tag.share == Share::kShared ? "shared" : "exclusive", tag.id.size());
  if (!aid.empty()) {
    std::vector<uint8_t> select = {g_select_cla, 0xA4, 0x04, 0x00,
                                   static_cast<uint8_t>(aid.size())};
    select.insert(select.end(), aid.begin(), aid.end());
    select.push_back(0x00);
    std::vector<uint8_t> response;
    const int32_t sent = reader.Transceive(tag, select, &response);
    printf("IsoDep transceive(SELECT by AID): 0x%08x", static_cast<unsigned>(sent));
    if (sent == kScardSuccess && response.size() >= 2) {
      printf(", SW %02X%02X, %zu data bytes", response[response.size() - 2], response.back(),
             response.size() - 2);
    }
    printf("\n");
  }
  if (g_fci_experiment && !aid.empty()) FciExperiment(reader, tag, aid);
  printf("present: 0x%08x\n", static_cast<unsigned>(reader.Present(tag)));
  reader.Release(&tag);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  ReaderPolicy policy;
  unsigned seconds = 0;
  Share share = Share::kExclusive;
  const char* aid = nullptr;
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--reader-is-nfc") == 0 && i + 1 < argc) {
      policy.nfc.push_back(argv[++i]);
    } else if (strcmp(argv[i], "--tag") == 0 && i + 1 < argc) {
      seconds = static_cast<unsigned>(strtoul(argv[++i], nullptr, 10));
      if (seconds == 0 || seconds > 120) return 2;
    } else if (strcmp(argv[i], "--shared") == 0) {
      share = Share::kShared;
    } else if (strcmp(argv[i], "--select-aid") == 0 && i + 1 < argc) {
      aid = argv[++i];
    } else if (strcmp(argv[i], "--fci-experiment") == 0) {
      g_fci_experiment = true;
    } else if (strcmp(argv[i], "--select-cla") == 0 && i + 1 < argc) {
      const unsigned long cla = strtoul(argv[++i], nullptr, 16);
      // 0xFF is the PC/SC pseudo-APDU class; the reader layer refuses it, so refuse it here too.
      if (cla > 0xFE) return 2;
      g_select_cla = static_cast<uint8_t>(cla);
    } else {
      fprintf(stderr,
              "usage: nfc_reader_probe [--reader-is-nfc NAME] [--tag SECONDS [--shared] "
              "[--select-aid HEX [--select-cla HEX]]]\n");
      return 2;
    }
  }
  if (seconds == 0) {
    if (aid != nullptr || share == Share::kShared) return 2;
    std::vector<Observation> seen;
    return Observe(policy, &seen);
  }
  return ReadTag(seconds, policy, share, aid);
}
