// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Host contracts of NFC reader-mode sessions and the broker wire
// (compat/devices/nfc/nfc_session.h, brokered_nfc.h;
// docs/decisions/0099-nfc-reader-mode-over-pcsc.md): the app-side session and
// ServeBrokeredNfc talk over a real Windows pipe, the host over a PC/SC backend
// that exists only in this test executable. The ATRs, UIDs and APDUs are
// synthetic; none comes from a real card. The policy callbacks stand in for
// system_server's answers (permission, foreground) that binderd relays.

#include "nfc/brokered_nfc.h"

#include <stdio.h>

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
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

const char kReader[] = "Example Corp Contacted SmartCard 0";
const Bytes kUid = {0x01, 0x02, 0x03, 0x04};
const Bytes kHistorical = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x01};

// 3B 8n 80 01 <historical> TCK: a PC/SC Part 3 ISO-DEP ATR.
Bytes IsoDepAtr() {
  Bytes atr = {0x3B, static_cast<uint8_t>(0x80 | kHistorical.size()), 0x80, 0x01};
  atr.insert(atr.end(), kHistorical.begin(), kHistorical.end());
  uint8_t tck = 0;
  for (size_t i = 1; i < atr.size(); ++i) tck ^= atr[i];
  atr.push_back(tck);
  return atr;
}

// One reader; a T=1 card that echoes each command followed by 90 00.
class FakeBackend final : public Backend {
 public:
  std::mutex mutex;
  bool present = false;
  int other_clients = 0;
  uint32_t generation = 1;
  std::map<CardHandle, uint32_t> connections;  // handle -> generation
  std::vector<Share> connects;
  std::vector<Bytes> transmitted;
  std::vector<std::pair<CardHandle, bool>> disconnects;
  CardHandle next = 100;

  void SetOtherClients(int count) {
    std::lock_guard<std::mutex> lock(mutex);
    other_clients = count;
  }

  void Insert() {
    std::lock_guard<std::mutex> lock(mutex);
    present = true;
    ++generation;
  }

  void Remove() {
    std::lock_guard<std::mutex> lock(mutex);
    present = false;
    ++generation;
  }

  size_t Connects() {
    std::lock_guard<std::mutex> lock(mutex);
    return connects.size();
  }

  size_t Transmitted() {
    std::lock_guard<std::mutex> lock(mutex);
    return transmitted.size();
  }

  bool Disconnected(bool* reset) {
    std::lock_guard<std::mutex> lock(mutex);
    if (disconnects.empty()) return false;
    *reset = disconnects.back().second;
    return true;
  }

  int32_t list_error = kScardSuccess;  // e.g. the Smart Card service refusing this identity

  int32_t ListReaders(std::vector<std::string>* readers) override {
    readers->clear();
    if (list_error != kScardSuccess) return list_error;
    readers->assign(1, kReader);
    return kScardSuccess;
  }

  int32_t WaitForChange(std::vector<ReaderState>* states, uint32_t timeout_ms) override {
    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      for (auto& state : *states) {
        const uint32_t actual = state.reader == kPnpNotification
                                    ? (1u << 16)
                                    : (generation << 16) | (present ? kStatePresent : kStateEmpty) |
                                          (other_clients ? kStateInUse : 0);
        state.atr = state.reader != kPnpNotification && present ? IsoDepAtr() : Bytes();
        state.event = actual | ((state.current & ~kStateChanged) != actual ? kStateChanged : 0);
        changed |= (state.event & kStateChanged) != 0;
      }
    }
    if (changed) return kScardSuccess;
    std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms < 5 ? timeout_ms : 5));
    return kScardTimeout;
  }

  void Cancel() override {}

  int32_t Connect(const std::string&, Share share, CardHandle* card, Bytes* atr,
                  Protocol* protocol) override {
    std::lock_guard<std::mutex> lock(mutex);
    connects.push_back(share);
    if (!present) return kScardNoSmartcard;
    if (share == Share::kExclusive && other_clients) return kScardSharingViolation;
    *card = next++;
    connections[*card] = generation;
    *atr = IsoDepAtr();
    *protocol = Protocol::kT1;
    return kScardSuccess;
  }

  int32_t BeginTransaction(CardHandle) override { return kScardSuccess; }
  void EndTransaction(CardHandle) override {}

  int32_t Transmit(CardHandle card, Protocol, const Bytes& command, Bytes* response) override {
    std::lock_guard<std::mutex> lock(mutex);
    response->clear();
    auto connection = connections.find(card);
    if (connection == connections.end()) return kScardInvalidParameter;
    transmitted.push_back(command);
    if (!present || connection->second != generation) return kScardRemovedCard;
    if (command == Bytes(std::begin(kGetUid), std::end(kGetUid))) {
      *response = kUid;
    } else {
      *response = command;
    }
    response->push_back(0x90);
    response->push_back(0x00);
    return kScardSuccess;
  }

  int32_t Status(CardHandle card) override {
    std::lock_guard<std::mutex> lock(mutex);
    auto connection = connections.find(card);
    if (connection == connections.end()) return kScardInvalidParameter;
    return present && connection->second == generation ? kScardSuccess : kScardRemovedCard;
  }

  void Disconnect(CardHandle card, bool reset) override {
    std::lock_guard<std::mutex> lock(mutex);
    disconnects.emplace_back(card, reset);
    connections.erase(card);
  }
};

struct Policy {
  std::atomic<bool> live{true};
  std::atomic<bool> start{true};
  std::atomic<int32_t> refusal{kAccessDenied};  // what a refused start answers
  std::atomic<bool> authorized{true};
  std::atomic<int> starts{0};
  std::atomic<int> checks{0};
  std::atomic<int> finishes{0};
  // The desktop host's foreground answer; without use_foreground the session
  // has no foreground rule (as before the rule moved into the broker).
  bool use_foreground = false;
  std::atomic<bool> foreground{true};
  uint32_t transient_ms = kForegroundTransientMs;
  uint32_t held_tag_ms = kForegroundHeldTagMs;
  // 0: settle for a shared connection at once (the tests that share a card).
  uint32_t exclusive_wait_ms = 0;

  BrokerPolicy Callbacks() {
    BrokerPolicy callbacks;
    callbacks.live = [this] { return live.load(); };
    callbacks.start = [this]() -> int32_t {
      ++starts;
      return start.load() ? static_cast<int32_t>(kScardSuccess) : refusal.load();
    };
    callbacks.authorized = [this] {
      ++checks;
      return authorized.load();
    };
    callbacks.finish = [this] {
      ++finishes;
      return true;
    };
    if (use_foreground) callbacks.foreground = [this] { return foreground.load(); };
    callbacks.foreground_transient_ms = transient_ms;
    callbacks.foreground_held_tag_ms = held_tag_ms;
    callbacks.exclusive_wait_ms = exclusive_wait_ms;
    return callbacks;
  }
};

// A connected pipe pair, as binderd hands the host one end and the app the other.
bool PipePair(HANDLE* host, HANDLE* app) {
  static int counter = 0;
  const std::wstring name = L"\\\\.\\pipe\\gesher-nfc-broker-test-" +
                            std::to_wstring(GetCurrentProcessId()) + L"-" +
                            std::to_wstring(++counter);
  *host = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE,
                           1, 1 << 17, 1 << 17, 0, nullptr);
  if (*host == INVALID_HANDLE_VALUE) return false;
  *app = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0,
                     nullptr, OPEN_EXISTING, 0, nullptr);
  if (*app == INVALID_HANDLE_VALUE) return false;
  return ConnectNamedPipe(*host, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
}

class Host {
 public:
  Host(FakeBackend& backend, const ReaderPolicy& readers, Policy& policy, HANDLE* app) {
    HANDLE host = INVALID_HANDLE_VALUE;
    Check(PipePair(&host, app), "pipe pair");
    host_ = host;
    BrokerPolicy callbacks = policy.Callbacks();
    thread_ = std::thread([this, &backend, readers, callbacks] {
      ServeBrokeredNfc(host_, backend, readers, callbacks);
      // As binderd does once the host has returned: the app sees the pipe break.
      CloseHandle(host_);
      done_ = true;
    });
  }
  ~Host() {
    if (thread_.joinable()) thread_.join();
  }
  bool Done(int wait_ms) {
    for (int i = 0; i < wait_ms / 5 && !done_; ++i) Sleep(5);
    return done_;
  }

 private:
  HANDLE host_ = INVALID_HANDLE_VALUE;
  std::thread thread_;
  std::atomic<bool> done_{false};
};

ReaderPolicy Marked() {
  ReaderPolicy policy;
  policy.nfc.push_back(kReader);
  return policy;
}

void Markings() {
  ReaderPolicy policy = ParseReaderMarkings("\xEF\xBB\xBF+Example Corp Contacted SmartCard 0\r\n"
                                            "-Example Corp Contactless SAM 0|junk\n+\n\n");
  Check(policy.nfc.size() == 1 && policy.nfc[0] == kReader, "markings: NFC entry");
  Check(policy.not_nfc.size() == 1 && policy.not_nfc[0] == "Example Corp Contactless SAM 0",
        "markings: not-NFC entry, '|' separates");
  Check(ParseReaderMarkings("+a\x01" "b").nfc.empty(), "markings: control characters refused");
  Check(ParseReaderMarkings(std::string(kMaxMarkingsText + 1, '+')).nfc.empty(),
        "markings: an oversized nfc-readers file is ignored");
  std::string many;
  for (int i = 0; i < 40; ++i) many += "+Reader " + std::to_string(i) + "\n";
  Check(ParseReaderMarkings(many).nfc.size() == kMaxMarkings, "markings: bounded count");
  Check(ClassifyReader(kReader, Marked()) == ReaderClass::kNfc &&
            ClassifyReader(kReader, ParseReaderMarkings("")) == ReaderClass::kUnknown,
        "markings: a marked contact-named reader is NFC, unmarked it is not");
}

// The reader count's shortcut: 0 without asking PC/SC or the host only when
// no reading of the file could mark a reader as NFC.
void NoNfcMarking() {
  Check(MarksNoNfcReader("") && MarksNoNfcReader("\r\n\n|  "), "no marking: empty");
  Check(MarksNoNfcReader("-Example Corp Contactless SAM 0|-Reader+1\n+\n + \njunk +x\n"),
        "no marking: only not-NFC entries, a bare '+' and a '+' inside an entry");
  Check(!MarksNoNfcReader("+" + std::string(kReader)), "no marking: a marked reader");
  Check(!MarksNoNfcReader("\xEF\xBB\xBF+a") && !MarksNoNfcReader("-b\n\xEF\xBB\xBF+a") &&
            !MarksNoNfcReader("-b\r\n\r+a\r") && !MarksNoNfcReader("-b| \t+a"),
        "no marking: U+FEFF and '\\r' anywhere, blanks around an entry");
  Check(!MarksNoNfcReader("+\xEF\xBB\xBF"),
        "no marking: an entry ParseReaderMarkings reads as a marking");
  Check(!MarksNoNfcReader("+a\x01" "b"),
        "no marking: an entry ParseReaderMarkings refuses still asks");
  std::string many;
  for (size_t i = 0; i < kMaxMarkings; ++i) many += "-Reader " + std::to_string(i) + "\n";
  Check(!MarksNoNfcReader(many + "+Late") &&
            !MarksNoNfcReader(std::string(kMaxMarkingsText, ' ') + "|+a"),
        "no marking: past kMaxMarkings or kMaxMarkingsText still asks");
  Check(ParseReaderMarkings("-b\n\xEF\xBB\xBF+a").nfc.empty() &&
            ParseReaderMarkings(std::string(kMaxMarkingsText, ' ') + "|+a").nfc.empty(),
        "no marking: where ParseReaderMarkings alone would find none");
}

void Refused() {
  FakeBackend fake;
  fake.Insert();
  Policy policy;
  policy.start = false;
  HANDLE app = INVALID_HANDLE_VALUE;
  {
    Host host(fake, Marked(), policy, &app);
    int32_t status = 0;
    auto session = OpenBrokeredSession(app, kFlagNfcA | kFlagNfcB, &status);
    Check(!session && status == kAccessDenied, "refused: the policy's refusal reaches the app");
    Check(host.Done(2000), "refused: the host returns");
  }
  Check(fake.Connects() == 0, "refused: no card connected without the policy");
  Check(policy.finishes == 1, "refused: the session is finished");

  // The reason reaches the app as its own code.
  Policy reasoned;
  reasoned.start = false;
  reasoned.refusal = kRefusedByPolicy;
  {
    Host host(fake, Marked(), reasoned, &app);
    int32_t status = 0;
    Check(!OpenBrokeredSession(app, kFlagNfcA, &status) && status == kRefusedByPolicy &&
              IsRefusal(status) && DescribeRefusal(status) != nullptr,
          "refused: the policy's reason code reaches the app");
  }
  Policy gone;
  gone.live = false;
  {
    Host host(fake, Marked(), gone, &app);
    int32_t status = 0;
    Check(!OpenBrokeredSession(app, kFlagNfcA, &status) && status == kRefusedNotLive &&
              gone.starts == 0,
          "refused: a process that is not live gets its own code, without the policy");
  }
  Policy odd;
  odd.start = false;
  odd.refusal = 0x1234;  // not a failure: the host does not pass it on as one
  {
    Host host(fake, Marked(), odd, &app);
    int32_t status = 0;
    Check(!OpenBrokeredSession(app, kFlagNfcA, &status) && status == kAccessDenied,
          "refused: an unexpected answer becomes E_ACCESSDENIED");
  }
  Check(fake.Connects() == 0, "refused: still no card connected");
  Policy background;
  background.start = false;
  background.refusal = kRefusedNotForeground;  // the host: the app's window is not foreground
  {
    Host host(fake, Marked(), background, &app);
    int32_t status = 0;
    Check(!OpenBrokeredSession(app, kFlagNfcA, &status) && status == kRefusedNotForeground &&
              DescribeRefusal(status) != nullptr,
          "refused: not in the foreground reaches the app as its own code");
  }
}

void Malformed() {
  FakeBackend fake;
  fake.Insert();
  Policy policy;
  HANDLE app = INVALID_HANDLE_VALUE;
  {
    Host host(fake, Marked(), policy, &app);
    uint32_t hello[3] = {0x12345678, kBrokerVersion, kFlagNfcA};
    DWORD written = 0;
    WriteFile(app, hello, sizeof(hello), &written, nullptr);
    Check(host.Done(6000), "malformed: the host returns");
    CloseHandle(app);
  }
  Check(policy.starts == 0 && fake.Connects() == 0, "malformed: no policy, no card");
}

void Reading() {
  FakeBackend fake;
  fake.Insert();
  Policy policy;
  HANDLE app = INVALID_HANDLE_VALUE;
  Host host(fake, Marked(), policy, &app);
  int32_t status = 0;
  auto session = OpenBrokeredSession(app, kFlagNfcB, &status);
  Check(session && status == kScardSuccess, "reading: session started");
  if (!session) return;
  TagInfo tag;
  Check(session->NextTag(200, &tag) == kScardSuccess, "reading: tag delivered");
  Check(tag.serial != 0 && tag.type == CardType::kIso14443_4 && tag.id == kUid &&
            tag.historical == kHistorical,
        "reading: serial, type, id and historical bytes");
  const Bytes select = {0x00, 0xA4, 0x04, 0x00, 0x02, 0x3F, 0x00, 0x00};
  Bytes response;
  Check(session->Transceive(tag.serial, select, &response) == kScardSuccess &&
            response.size() == select.size() + 2 && response.back() == 0x00,
        "reading: the card's answer comes back");
  const size_t sent = fake.Transmitted();
  Check(session->Transceive(tag.serial, {0xFF, 0x82, 0x00, 0x00, 0x06}, &response) ==
                kScardInvalidParameter &&
            response.empty(),
        "reading: CLA FF refused");
  Check(session->Transceive(tag.serial, Bytes(kMaxTransceiveLength + 1, 0x00), &response) ==
            kScardInvalidParameter,
        "reading: longer than IsoDep's limit refused");
  Check(fake.Transmitted() == sent, "reading: refused commands never reach the card");
  Check(session->Transceive(tag.serial + 1, select, &response) == kScardRemovedCard,
        "reading: another serial is a lost tag");
  Check(session->Present(tag.serial) == kScardSuccess, "reading: present");
  Check(session->NextTag(30, &tag) == kScardTimeout, "reading: the same card is not delivered twice");

  fake.Remove();
  TagInfo gone;
  session->NextTag(30, &gone);
  Check(session->Present(tag.serial) == kScardRemovedCard, "reading: removed card is lost");
  fake.Insert();
  TagInfo again;
  Check(session->NextTag(200, &again) == kScardSuccess && again.serial > tag.serial,
        "reading: a returning card is a new tag");
  session.reset();
  Check(host.Done(2000), "reading: stop ends the host");
  bool reset = false;
  Check(fake.Disconnected(&reset) && reset, "reading: an exclusive card is reset on stop");
  Check(policy.finishes == 1 && policy.checks > 0, "reading: policy asked, session finished");
}

void Revoked() {
  FakeBackend fake;
  fake.Insert();
  fake.other_clients = 1;  // the reader is INUSE: the session shares the card
  Policy policy;
  HANDLE app = INVALID_HANDLE_VALUE;
  Host host(fake, Marked(), policy, &app);
  int32_t status = 0;
  auto session = OpenBrokeredSession(app, kFlagNfcA, &status);
  TagInfo tag;
  Check(session && session->NextTag(200, &tag) == kScardSuccess, "revoked: tag delivered");
  if (!session) return;
  policy.authorized = false;  // e.g. the app left the foreground
  Check(host.Done(2000), "revoked: the host ends the session by itself");
  bool reset = true;
  Check(fake.Disconnected(&reset) && !reset, "revoked: a shared card is released, not reset");
  Bytes response;
  const int32_t rc = session->Transceive(tag.serial, {0x00, 0xB0, 0x00, 0x00, 0x00}, &response);
  Check(rc == kBrokerLost || rc == kAccessDenied, "revoked: the app's next command fails");
  Check(session->NextTag(10, &tag) == kBrokerLost, "revoked: no more tags");
}

void RevokedAtDiscovery() {
  FakeBackend fake;
  Policy policy;
  HANDLE app = INVALID_HANDLE_VALUE;
  Host host(fake, Marked(), policy, &app);
  int32_t status = 0;
  auto session = OpenBrokeredSession(app, kFlagNfcA, &status);
  Check(session != nullptr, "discovery: session started");
  if (!session) return;
  // Refuse after the command arrives but before the tag goes out.
  std::thread later([&] {
    Sleep(20);
    fake.Insert();
    policy.authorized = false;
  });
  TagInfo tag;
  int32_t rc = kScardTimeout;
  for (int i = 0; i < 20 && rc == kScardTimeout; ++i) rc = session->NextTag(50, &tag);
  later.join();
  Check(rc == kAccessDenied || rc == kBrokerLost, "discovery: a refused session delivers no tag");
  Check(tag.serial == 0, "discovery: no tag fields");
  Check(host.Done(2000), "discovery: the host returns");
}

void NoPollingFlags() {
  FakeBackend fake;
  fake.Insert();
  Policy policy;
  HANDLE app = INVALID_HANDLE_VALUE;
  Host host(fake, Marked(), policy, &app);
  int32_t status = 0;
  auto session = OpenBrokeredSession(app, 0x4 /* NFC-F only */, &status);
  TagInfo tag;
  Check(session && session->NextTag(50, &tag) == kScardTimeout, "flags: NFC-F only finds nothing");
  Check(fake.Connects() == 0, "flags: nothing connected");
}

void UnmarkedReader() {
  FakeBackend fake;
  fake.Insert();
  Policy policy;
  HANDLE app = INVALID_HANDLE_VALUE;
  Host host(fake, ReaderPolicy{}, policy, &app);
  int32_t status = 0;
  auto session = OpenBrokeredSession(app, kFlagNfcA, &status);
  TagInfo tag;
  Check(session && session->NextTag(50, &tag) == kScardNoReadersAvailable,
        "unmarked: a contact-named reader without a marking is no NFC reader");
  Check(fake.Connects() == 0, "unmarked: nothing connected");
}

// The protected system server's question, answered by the desktop host.
uint32_t CountThroughHost(FakeBackend& fake, const ReaderPolicy& readers, int32_t* status) {
  HANDLE host = INVALID_HANDLE_VALUE, app = INVALID_HANDLE_VALUE;
  Check(PipePair(&host, &app), "count: pipe pair");
  std::thread serve([&] {
    ServeBrokeredReaderCount(host, fake, readers);
    CloseHandle(host);
  });
  uint32_t count = 99;
  *status = QueryBrokeredReaderCount(app, &count);
  serve.join();
  return count;
}

void ReaderCountQuery() {
  FakeBackend fake;
  fake.Insert();
  int32_t status = 0;
  Check(CountThroughHost(fake, Marked(), &status) == 1 && status == kScardSuccess,
        "count: a marked reader counts");
  Check(CountThroughHost(fake, ReaderPolicy{}, &status) == 0 && status == kScardSuccess,
        "count: an unmarked contact-named reader does not");
  // Windows stops the Smart Card service while the PC has no reader: the host
  // answers no reader, which the system server takes as final.
  for (const int32_t stopped : {kScardNoService, kScardServiceStopped, kScardNoReadersAvailable}) {
    fake.list_error = stopped;
    Check(CountThroughHost(fake, Marked(), &status) == 0 && status == kScardSuccess,
          "count: the Smart Card service not running is no reader");
  }
  fake.list_error = static_cast<int32_t>(0x00000005);
  Check(CountThroughHost(fake, Marked(), &status) == 0 && status == 5,
        "count: the host's failure reaches the system server, with no readers");
  Check(fake.Connects() == 0, "count: no card connected");
  uint32_t count = 7;
  Check(QueryBrokeredReaderCount(INVALID_HANDLE_VALUE, &count) == kBrokerLost && count == 0,
        "count: no broker, no readers");
  // A host that never answers: the query gives up instead of blocking the system server.
  HANDLE host = INVALID_HANDLE_VALUE, app = INVALID_HANDLE_VALUE;
  Check(PipePair(&host, &app), "count: pipe pair");
  const ULONGLONG started = GetTickCount64();
  Check(QueryBrokeredReaderCount(app, &count) == kBrokerLost && count == 0 &&
            GetTickCount64() - started < 8000,
        "count: a silent host is bounded");
  CloseHandle(host);

  // The system server's retries: only a lost connection (binderd or the host
  // not up yet) is asked again, and no attempt starts after the budget.
  int opened = 0;
  ULONGLONG begun = GetTickCount64();
  Check(CountBrokeredReaders([&] { ++opened; return INVALID_HANDLE_VALUE; }, 1200, &count) ==
                kBrokerLost && count == 0,
        "count: no broker after the retries, no readers");
  Check(opened >= 2 && GetTickCount64() - begun < 1200,
        "count: a lost connection is asked again within the budget");
  // The host's answer is final: asked once, whatever it says.
  const int32_t answers[] = {kScardNoService, static_cast<int32_t>(0x00000005), kScardSuccess};
  for (const int32_t answer : answers) {
    fake.list_error = answer;
    HANDLE served = INVALID_HANDLE_VALUE, asking = INVALID_HANDLE_VALUE;
    Check(PipePair(&served, &asking), "count: pipe pair");
    std::thread serve([&] {
      ServeBrokeredReaderCount(served, fake, Marked());
      CloseHandle(served);
    });
    opened = 0;
    begun = GetTickCount64();
    const int32_t rc = CountBrokeredReaders(
        [&] { return ++opened == 1 ? asking : INVALID_HANDLE_VALUE; }, kReaderCountBudgetMs,
        &count);
    serve.join();
    Check(opened == 1 && GetTickCount64() - begun < kReaderCountRetryMs,
          "count: the host's answer is not asked again");
    Check(answer == static_cast<int32_t>(0x00000005)
              ? rc == answer && count == 0
              : rc == kScardSuccess && count == (answer == kScardSuccess ? 1u : 0u),
          "count: the host's answer is kept");
  }
  fake.list_error = kScardSuccess;
}

void Direct() {
  FakeBackend fake;
  fake.Insert();
  std::vector<std::string> readers;
  Check(ContactlessReaders(fake, Marked(), &readers) == kScardSuccess && readers.size() == 1,
        "direct: the marked reader is listed");
  Check(ContactlessReaders(fake, ReaderPolicy{}, &readers) == kScardSuccess && readers.empty(),
        "direct: unmarked, no reader");
  fake.list_error = kScardNoService;
  Check(ContactlessReaders(fake, Marked(), &readers) == kScardSuccess && readers.empty(),
        "direct: the Smart Card service not running is no reader");
  fake.list_error = kScardSuccess;
  Check(fake.Connects() == 0, "direct: listing connects nothing");
  DirectSession session(fake, Marked(), kFlagNfcA);
  TagInfo first;
  Check(session.NextTag(200, &first) == kScardSuccess, "direct: tag");
  fake.Remove();
  fake.Insert();
  TagInfo second;
  Check(session.NextTag(200, &second) == kScardSuccess && second.serial != first.serial,
        "direct: a newer card replaces the tag");
  Bytes response;
  Check(session.Transceive(first.serial, {0x00, 0xB0, 0x00, 0x00, 0x00}, &response) ==
            kScardRemovedCard,
        "direct: the replaced tag is lost");
  Check(session.Transceive(second.serial, {0x00, 0xB0, 0x00, 0x00, 0x00}, &response) ==
            kScardSuccess,
        "direct: the new tag answers");
}

// --- the foreground rule and the reasons that reach the app -------------------------

// Raw wire access for the cases the app-side session cannot time: commands
// written ahead of the answers they wait for.
bool WriteAll(HANDLE pipe, const void* data, DWORD size) {
  DWORD written = 0;
  return WriteFile(pipe, data, size, &written, nullptr) && written == size;
}

bool ReadAll(HANDLE pipe, void* data, DWORD size, int timeout_ms) {
  auto* bytes = static_cast<BYTE*>(data);
  const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout_ms);
  while (size) {
    DWORD ready = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &ready, nullptr)) return false;
    if (!ready) {
      if (GetTickCount64() >= deadline) return false;
      Sleep(1);
      continue;
    }
    DWORD got = 0;
    if (!ReadFile(pipe, bytes, (std::min)(size, ready), &got, nullptr) || !got) return false;
    bytes += got;
    size -= got;
  }
  return true;
}

#pragma pack(push, 1)
struct RawHello {
  uint32_t magic, version, flags;
};
struct RawNext {
  uint8_t op;
  uint32_t wait;
};
struct RawTransceive {
  uint8_t op;
  uint64_t serial;
  uint32_t length;
  uint8_t apdu[5];
};
#pragma pack(pop)

// The policy ends the session while a command waits: that command is answered
// with the reason, in its own reply's shape, at once (not at the app's 5 s
// exchange deadline, which is what 0x8007006D after a silent end was).
void ReasonForWaitingCommand() {
  FakeBackend fake;
  for (int variant = 0; variant < 2; ++variant) {
    Policy policy;
    policy.use_foreground = true;
    policy.foreground = false;  // lost right after the start
    policy.transient_ms = 0;
    policy.held_tag_ms = 0;
    HANDLE app = INVALID_HANDLE_VALUE;
    Host host(fake, Marked(), policy, &app);
    const RawHello hello{kBrokerMagic, kBrokerVersion, kFlagNfcA};
    const RawNext next{1, 50};
    const RawTransceive transceive{2, 7, 5, {0x00, 0xB2, 0x01, 0x04, 0x00}};
    // Hello and the first command go out together: the command waits while
    // the host answers the Hello and then finds the foreground gone.
    Check(WriteAll(app, &hello, sizeof(hello)), "reason: hello written");
    Check(variant == 0 ? WriteAll(app, &next, sizeof(next))
                       : WriteAll(app, &transceive, sizeof(transceive)),
          "reason: command written ahead");
    int32_t started = -1, status = 0;
    const ULONGLONG before = GetTickCount64();
    Check(ReadAll(app, &started, sizeof(started), 3000) && started == kScardSuccess,
          "reason: the session started");
    Check(ReadAll(app, &status, sizeof(status), 3000) && status == kRefusedNotForeground,
          variant == 0 ? "reason: a waiting NextTag is answered: not in the foreground"
                       : "reason: a waiting transceive is answered: not in the foreground");
    if (variant == 1) {
      uint32_t length = 99;
      Check(ReadAll(app, &length, sizeof(length), 3000) && length == 0,
            "reason: the transceive answer carries no bytes");
    }
    Check(GetTickCount64() - before < 2000, "reason: answered well before the exchange deadline");
    const uint8_t ack = 0x41;
    WriteAll(app, &ack, 1);
    Check(host.Done(3000), "reason: the host returns after the acknowledgement");
    CloseHandle(app);
  }
}

// The app-side session keeps the reason: the poller's next call says why the
// session ended, and IsoDep's transceive gets it too.
void ReasonKeptByTheSession() {
  FakeBackend fake;
  fake.Insert();
  Policy policy;
  policy.use_foreground = true;
  policy.transient_ms = 0;
  policy.held_tag_ms = 0;
  HANDLE app = INVALID_HANDLE_VALUE;
  Host host(fake, Marked(), policy, &app);
  int32_t status = 0;
  auto session = OpenBrokeredSession(app, kFlagNfcA, &status);
  TagInfo tag;
  Check(session && session->NextTag(200, &tag) == kScardSuccess, "kept: tag delivered");
  if (!session) return;
  policy.foreground = false;
  // Keep a command in flight so the host answers one with its reason.
  int32_t rc = kScardSuccess;
  Bytes response;
  const ULONGLONG before = GetTickCount64();
  for (int i = 0; i < 200 && rc == kScardSuccess; ++i) {
    rc = session->Transceive(tag.serial, {0x00, 0xB2, 0x01, 0x04, 0x00}, &response);
  }
  Check(rc == kRefusedNotForeground || rc == kBrokerLost, "kept: the read ends");
  Check(GetTickCount64() - before < 3000, "kept: without waiting for the exchange deadline");
  if (rc == kRefusedNotForeground) {
    Check(session->Present(tag.serial) == kRefusedNotForeground &&
              session->NextTag(10, &tag) == kRefusedNotForeground,
          "kept: later calls give the same reason");
  }
  Check(host.Done(3000), "kept: the host returns");
}

// A moment without the foreground (activation moving) does not end a session.
void ForegroundTransient() {
  FakeBackend fake;
  Policy policy;
  policy.use_foreground = true;
  policy.transient_ms = 600;
  policy.held_tag_ms = 600;
  HANDLE app = INVALID_HANDLE_VALUE;
  Host host(fake, Marked(), policy, &app);
  int32_t status = 0;
  auto session = OpenBrokeredSession(app, kFlagNfcA, &status);
  Check(session != nullptr, "transient: session started");
  if (!session) return;
  TagInfo tag;
  policy.foreground = false;
  Check(session->NextTag(150, &tag) == kScardTimeout, "transient: still polling without it");
  Sleep(100);
  policy.foreground = true;
  fake.Insert();
  int32_t rc = kScardTimeout;
  for (int i = 0; i < 10 && rc == kScardTimeout; ++i) rc = session->NextTag(100, &tag);
  Check(rc == kScardSuccess, "transient: the session lived on and delivers the card");
}

// A read the user started in the foreground is finished even when the
// foreground moves (the shell's device UI, another window), within the
// held-tag allowance; after it, the session ends.
void ForegroundHeldTag() {
  FakeBackend fake;
  fake.Insert();
  Policy policy;
  policy.use_foreground = true;
  policy.transient_ms = 100;
  policy.held_tag_ms = 800;
  HANDLE app = INVALID_HANDLE_VALUE;
  Host host(fake, Marked(), policy, &app);
  int32_t status = 0;
  auto session = OpenBrokeredSession(app, kFlagNfcB, &status);
  TagInfo tag;
  Check(session && session->NextTag(200, &tag) == kScardSuccess, "held: tag delivered");
  if (!session) return;
  policy.foreground = false;
  const ULONGLONG lost = GetTickCount64();
  Bytes response;
  bool reading = true;
  // The read goes on past the transient allowance: the app holds the tag.
  while (GetTickCount64() - lost < 400) {
    reading &= session->Transceive(tag.serial, {0x00, 0xB2, 0x01, 0x04, 0x00}, &response) ==
               kScardSuccess;
    Sleep(20);
  }
  Check(reading, "held: the read goes on without the foreground");
  Check(session->Present(tag.serial) == kScardSuccess, "held: the tag is still present");
  // Past the held-tag allowance the session ends.
  Check(host.Done(3000), "held: the session ends after the allowance");
  const ULONGLONG ended = GetTickCount64() - lost;
  Check(ended >= 700 && ended < 3000, "held: not before the allowance");
  bool reset = false;
  Check(fake.Disconnected(&reset) && reset, "held: the exclusive card is released and reset");
}

// No new card is delivered without the foreground, even within the held-tag
// allowance: that allowance finishes a card, it does not find one.
void ForegroundNoNewTag() {
  FakeBackend fake;
  fake.Insert();
  Policy policy;
  policy.use_foreground = true;
  policy.transient_ms = 100;
  policy.held_tag_ms = 5000;
  HANDLE app = INVALID_HANDLE_VALUE;
  Host host(fake, Marked(), policy, &app);
  int32_t status = 0;
  auto session = OpenBrokeredSession(app, kFlagNfcA, &status);
  TagInfo first;
  Check(session && session->NextTag(200, &first) == kScardSuccess, "new tag: first delivered");
  if (!session) return;
  policy.foreground = false;
  Sleep(200);  // past the transient allowance; the first card is still held
  fake.Remove();
  fake.Insert();
  TagInfo second;
  int32_t rc = kScardTimeout;
  for (int i = 0; i < 20 && (rc == kScardTimeout || rc == kScardSuccess) && second.serial == 0; ++i) {
    rc = session->NextTag(100, &second);
  }
  Check(second.serial == 0, "new tag: not delivered without the foreground");
  Check(rc == kRefusedNotForeground || rc == kBrokerLost, "new tag: the session ends with why");
}

// Right after a card arrives, another client probing it is waited out for an
// exclusive connection; one that keeps holding the card is shared with.
void ExclusivePreferred() {
  {
    FakeBackend fake;
    fake.SetOtherClients(1);  // Windows' device enumeration probing the new card
    fake.Insert();
    DirectSession session(fake, Marked(), kFlagNfcA, 1500);
    std::thread done([&] {
      Sleep(300);
      fake.SetOtherClients(0);
    });
    TagInfo tag;
    int32_t rc = kScardTimeout;
    for (int i = 0; i < 20 && rc == kScardTimeout; ++i) rc = session.NextTag(100, &tag);
    done.join();
    Check(rc == kScardSuccess && !session.HeldShared(),
          "exclusive: a probing client is waited out, the tag is exclusive");
  }
  {
    FakeBackend fake;
    fake.SetOtherClients(1);  // a vendor service that keeps every card
    fake.Insert();
    DirectSession session(fake, Marked(), kFlagNfcA, 300);
    const ULONGLONG before = GetTickCount64();
    TagInfo tag;
    int32_t rc = kScardTimeout;
    for (int i = 0; i < 20 && rc == kScardTimeout; ++i) rc = session.NextTag(100, &tag);
    const ULONGLONG waited = GetTickCount64() - before;
    Check(rc == kScardSuccess && session.HeldShared(), "exclusive: a holding client is shared with");
    Check(waited >= 250 && waited < 2000, "exclusive: after the wait, not before");
  }
}

}  // namespace

int main() {
  Markings();
  NoNfcMarking();
  Refused();
  Malformed();
  Reading();
  Revoked();
  RevokedAtDiscovery();
  NoPollingFlags();
  UnmarkedReader();
  ReaderCountQuery();
  Direct();
  ReasonForWaitingCommand();
  ReasonKeptByTheSession();
  ForegroundTransient();
  ForegroundHeldTag();
  ForegroundNoNewTag();
  ExclusivePreferred();
  if (g_failures != 0) {
    fprintf(stderr, "nfc_broker_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
  }
  printf("nfc_broker_test all passed: %d checks\n", g_checks);
  return 0;
}
