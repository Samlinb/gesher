// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Gesher (devices track, docs/decisions/0099-nfc-reader-mode-over-pcsc.md): see
// brokered_nfc.h. Both ends use the pipe nonblocking with deadlines, as the
// brokered camera does, so a peer that stops answering cannot hold the other.
//
// Wire (native little-endian, fixed sizes):
//   app -> host: Hello {magic, version, flags}          <- {status:i32}
//   then commands {op:u8} and their payloads:
//   kNext {timeout_ms:u32}                              <- {status:i32}[, Found]
//     Found = {serial:u64, type:u32, id_len:u32, id, historical_len:u32, historical}
//   kTransceive {serial:u64, length:u32, APDU}          <- {status:i32, length:u32, answer}
//   kPresent {serial:u64}                               <- {status:i32}
//   kRelease {serial:u64}                               <- {status:i32}
//   kStop                                               <- {status:i32}
// A reply with kAccessDenied or a refusal code (nfc_refusal.h), or a refused
// Hello, ends the session; the app then writes one acknowledgement byte, so the
// reply is read before the host returns and the broker disconnects the pipe.
// When the policy ends a session while a command waits, the host answers that
// command with the reason (kRefusedNotLive, kRefusedNotForeground or
// kAccessDenied) instead of leaving the app to its exchange deadline.

#include "brokered_nfc.h"

#include <algorithm>

namespace gesher::devices::nfc {
namespace {

constexpr ULONGLONG kExchangeMs = 5000;
constexpr ULONGLONG kAckMs = 1500;
constexpr ULONGLONG kAuthorizationProbeMs = 50;
constexpr DWORD kCommandPollMs = 5;

constexpr uint8_t kNext = 1;
constexpr uint8_t kTransceive = 2;
constexpr uint8_t kPresent = 3;
constexpr uint8_t kRelease = 4;
constexpr uint8_t kStop = 5;
constexpr uint8_t kAck = 0x41;

struct Hello {
  uint32_t magic;
  uint32_t version;
  uint32_t flags;
};

// The reader query's only message, host -> system server; then one ack byte back.
struct ReaderCount {
  uint32_t magic;
  uint32_t version;
  int32_t status;
  uint32_t count;
};

bool TransferBytes(HANDLE pipe, void* data, DWORD size, bool write, ULONGLONG deadline) {
  auto* bytes = static_cast<BYTE*>(data);
  while (size) {
    if (GetTickCount64() >= deadline) return false;
    DWORD moved = 0;
    const BOOL ok = write ? WriteFile(pipe, bytes, size, &moved, nullptr)
                          : ReadFile(pipe, bytes, size, &moved, nullptr);
    // A nonblocking read with nothing to read fails with ERROR_NO_DATA; a write
    // fails so only when the other end is closing (a full pipe writes 0 bytes).
    if (!ok && (write || GetLastError() != ERROR_NO_DATA)) return false;
    if (!moved) {
      Sleep(1);
      continue;
    }
    bytes += moved;
    size -= moved;
  }
  return true;
}

template <typename T>
bool Transfer(HANDLE pipe, T& value, bool write, ULONGLONG deadline) {
  return TransferBytes(pipe, &value, sizeof(value), write, deadline);
}

bool SendBytes(HANDLE pipe, const std::vector<uint8_t>& bytes, ULONGLONG deadline) {
  uint32_t length = static_cast<uint32_t>(bytes.size());
  return Transfer(pipe, length, true, deadline) &&
         TransferBytes(pipe, const_cast<uint8_t*>(bytes.data()), length, true, deadline);
}

bool ReceiveBytes(HANDLE pipe, size_t limit, std::vector<uint8_t>* bytes, ULONGLONG deadline) {
  uint32_t length = 0;
  if (!Transfer(pipe, length, false, deadline) || length > limit) return false;
  bytes->resize(length);
  return TransferBytes(pipe, bytes->data(), length, false, deadline);
}

bool Nonblocking(HANDLE pipe) {
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  return SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr) != FALSE;
}

// A reply that ends the session: the policy's E_ACCESSDENIED or a reason code.
bool EndsSession(int32_t status) { return status == kAccessDenied || IsRefusal(status); }

// --- the app side ---------------------------------------------------------------------

class BrokeredSession final : public Session {
 public:
  explicit BrokeredSession(HANDLE pipe) : pipe_(pipe) {}

  ~BrokeredSession() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!lost_) {
      const ULONGLONG deadline = GetTickCount64() + kAckMs;
      uint8_t op = kStop;
      int32_t status = 0;
      uint8_t ack = kAck;
      if (Transfer(pipe_, op, true, deadline) && Transfer(pipe_, status, false, deadline)) {
        Transfer(pipe_, ack, true, deadline);
      }
    }
    CloseHandle(pipe_);
  }

  int32_t NextTag(uint32_t timeout_ms, TagInfo* tag) override {
    *tag = TagInfo{};
    std::lock_guard<std::mutex> lock(mutex_);
    if (lost_) return lost_status_;
    uint32_t wait = (std::min)(timeout_ms, kMaxPollMs);
    const ULONGLONG deadline = GetTickCount64() + wait + kExchangeMs;
    uint8_t op = kNext;
    int32_t status = 0;
    if (!Transfer(pipe_, op, true, deadline) || !Transfer(pipe_, wait, true, deadline) ||
        !Transfer(pipe_, status, false, deadline)) {
      return Lost();
    }
    if (EndsSession(status)) return Ended(status);
    if (status != kScardSuccess) return status;
    uint64_t serial = 0;
    uint32_t type = 0;
    if (!Transfer(pipe_, serial, false, deadline) || !Transfer(pipe_, type, false, deadline) ||
        !ReceiveBytes(pipe_, kMaxIdLength, &tag->id, deadline) ||
        !ReceiveBytes(pipe_, kMaxHistoricalLength, &tag->historical, deadline) || serial == 0 ||
        (type != static_cast<uint32_t>(CardType::kIso14443_4) &&
         type != static_cast<uint32_t>(CardType::kCalypso))) {
      *tag = TagInfo{};
      return Lost();
    }
    tag->serial = serial;
    tag->type = static_cast<CardType>(type);
    return kScardSuccess;
  }

  int32_t Transceive(uint64_t serial, const std::vector<uint8_t>& command,
                     std::vector<uint8_t>* response) override {
    response->clear();
    // The host enforces these too; refusing here keeps a refused command off the wire.
    if (command.empty() || command.size() > kMaxTransceiveLength || command[0] == 0xFF) {
      return kScardInvalidParameter;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (lost_) return lost_status_;
    const ULONGLONG deadline = GetTickCount64() + kExchangeMs;
    uint8_t op = kTransceive;
    int32_t status = 0;
    if (!Transfer(pipe_, op, true, deadline) || !Transfer(pipe_, serial, true, deadline) ||
        !SendBytes(pipe_, command, deadline) || !Transfer(pipe_, status, false, deadline) ||
        !ReceiveBytes(pipe_, kMaxResponseLength, response, deadline)) {
      response->clear();
      return Lost();
    }
    if (EndsSession(status)) {
      response->clear();
      return Ended(status);
    }
    if (status != kScardSuccess) response->clear();
    return status;
  }

  int32_t Present(uint64_t serial) override { return Simple(kPresent, serial); }

  void Release(uint64_t serial) override { Simple(kRelease, serial); }

 private:
  int32_t Simple(uint8_t op, uint64_t serial) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lost_) return lost_status_;
    const ULONGLONG deadline = GetTickCount64() + kExchangeMs;
    int32_t status = 0;
    if (!Transfer(pipe_, op, true, deadline) || !Transfer(pipe_, serial, true, deadline) ||
        !Transfer(pipe_, status, false, deadline)) {
      return Lost();
    }
    if (EndsSession(status)) return Ended(status);
    return status;
  }

  int32_t Lost() {
    lost_ = true;
    lost_status_ = kBrokerLost;
    return kBrokerLost;
  }

  // The host ended the session after this reply: acknowledge it. Later calls
  // answer with the same reason, so the poller's log says why the session ended.
  int32_t Ended(int32_t status) {
    uint8_t ack = kAck;
    Transfer(pipe_, ack, true, GetTickCount64() + kAckMs);
    lost_ = true;
    lost_status_ = status;
    return status;
  }

  HANDLE pipe_;
  std::mutex mutex_;  // one exchange at a time
  bool lost_ = false;
  int32_t lost_status_ = kBrokerLost;  // what calls answer once lost_
};

// --- the host side --------------------------------------------------------------------

// Waits for the app's next command, asking the policy every 50 ms meanwhile.
// kScardSuccess with *op read; the policy's reason to end the session (with
// *op read and *pending set when a command was waiting for an answer); or
// kBrokerLost when the pipe broke.
int32_t AwaitCommand(HANDLE pipe, uint8_t* op, bool* pending,
                     const std::function<int32_t()>& refusal) {
  *pending = false;
  ULONGLONG next_check = 0;
  for (;;) {
    const ULONGLONG now = GetTickCount64();
    if (now >= next_check) {
      const int32_t refused = refusal();
      if (refused != kScardSuccess) {
        // A command already waiting gets the reason as its answer.
        DWORD waiting = 0;
        *pending = PeekNamedPipe(pipe, nullptr, 0, nullptr, &waiting, nullptr) && waiting &&
                   Transfer(pipe, *op, false, now + kExchangeMs);
        return refused;
      }
      next_check = now + kAuthorizationProbeMs;
    }
    DWORD ready = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &ready, nullptr)) return kBrokerLost;
    if (ready) {
      if (!Transfer(pipe, *op, false, now + kExchangeMs)) return kBrokerLost;
      const int32_t refused = refusal();
      *pending = refused != kScardSuccess;
      return refused;
    }
    Sleep(kCommandPollMs);
  }
}

void AwaitAck(HANDLE pipe) {
  uint8_t ack = 0;
  Transfer(pipe, ack, false, GetTickCount64() + kAckMs);
}

// The session ends while the app waits for the answer to `op`: read the rest of
// the command and answer it with `reason`, in the shape of its reply, so the app
// learns why at once instead of at its exchange deadline.
void RefuseCommand(HANDLE pipe, uint8_t op, int32_t reason) {
  const ULONGLONG deadline = GetTickCount64() + kExchangeMs;
  if (op == kNext) {
    uint32_t wait = 0;
    if (!Transfer(pipe, wait, false, deadline) || !Transfer(pipe, reason, true, deadline)) return;
  } else if (op == kTransceive) {
    uint64_t serial = 0;
    std::vector<uint8_t> command;
    if (!Transfer(pipe, serial, false, deadline) ||
        !ReceiveBytes(pipe, kMaxTransceiveLength, &command, deadline) ||
        !Transfer(pipe, reason, true, deadline) || !SendBytes(pipe, {}, deadline)) {
      return;
    }
  } else if (op == kPresent || op == kRelease) {
    uint64_t serial = 0;
    if (!Transfer(pipe, serial, false, deadline) || !Transfer(pipe, reason, true, deadline)) return;
  } else if (op == kStop) {
    int32_t stopped = kScardSuccess;  // the app is ending it anyway: no reason needed
    if (!Transfer(pipe, stopped, true, deadline)) return;
  } else {
    return;  // not a command of this protocol
  }
  AwaitAck(pipe);
}

void Serve(HANDLE pipe, Backend& backend, const ReaderPolicy& readers, const BrokerPolicy& policy) {
  Hello hello{};
  int32_t status = kAccessDenied;
  if (!Transfer(pipe, hello, false, GetTickCount64() + kExchangeMs) ||
      hello.magic != kBrokerMagic || hello.version != kBrokerVersion) {
    return;
  }
  status = policy.live() ? policy.start() : kRefusedNotLive;
  if (status != kScardSuccess && status != kAccessDenied && !IsRefusal(status)) status = kAccessDenied;
  const bool started = status == kScardSuccess;
  if (!Transfer(pipe, status, true, GetTickCount64() + kExchangeMs)) return;
  if (!started) {
    AwaitAck(pipe);
    return;
  }
  DirectSession session(backend, readers, hello.flags, policy.exclusive_wait_ms);
  // Why the session may not go on now, or kScardSuccess. `new_tag`: a card is
  // about to be given to the app, which needs the foreground (transient rule);
  // otherwise a held tag keeps the longer allowance (BrokerPolicy).
  ULONGLONG foreground_seen = GetTickCount64();  // start() found the foreground
  const auto refusal = [&](bool new_tag) -> int32_t {
    if (!policy.live()) return kRefusedNotLive;
    if (policy.foreground) {
      const ULONGLONG now = GetTickCount64();
      if (policy.foreground()) {
        foreground_seen = now;
      } else {
        const uint32_t allowance =
            !new_tag && session.HoldsTag()
                ? (std::max)(policy.foreground_held_tag_ms, policy.foreground_transient_ms)
                : policy.foreground_transient_ms;
        if (now - foreground_seen >= allowance) return kRefusedNotForeground;
      }
    }
    // pcsc.h's and nfc_session.h's codes are different anonymous enums.
    return policy.authorized() ? static_cast<int32_t>(kScardSuccess)
                               : static_cast<int32_t>(kAccessDenied);
  };
  uint8_t op = 0;
  for (;;) {
    bool pending = false;
    status = AwaitCommand(pipe, &op, &pending, [&] { return refusal(false); });
    if (status != kScardSuccess) {
      if (pending) RefuseCommand(pipe, op, status);
      break;
    }
    const ULONGLONG deadline = GetTickCount64() + kExchangeMs;
    if (op == kNext) {
      uint32_t wait = 0;
      if (!Transfer(pipe, wait, false, deadline)) return;
      TagInfo tag;
      status = session.NextTag((std::min)(wait, kMaxPollMs), &tag);
      if (status == kScardSuccess) {
        const int32_t refused = refusal(true);
        if (refused != kScardSuccess) {
          session.Release(tag.serial);
          status = refused;
        }
      }
      const ULONGLONG reply = GetTickCount64() + kExchangeMs;
      if (!Transfer(pipe, status, true, reply)) return;
      if (EndsSession(status)) {
        AwaitAck(pipe);
        return;
      }
      if (status != kScardSuccess) continue;
      uint32_t type = static_cast<uint32_t>(tag.type);
      if (!Transfer(pipe, tag.serial, true, reply) || !Transfer(pipe, type, true, reply) ||
          !SendBytes(pipe, tag.id, reply) || !SendBytes(pipe, tag.historical, reply)) {
        return;
      }
    } else if (op == kTransceive) {
      uint64_t serial = 0;
      std::vector<uint8_t> command;
      // A command longer than IsoDep's limit is a protocol violation, not a request.
      if (!Transfer(pipe, serial, false, deadline) ||
          !ReceiveBytes(pipe, kMaxTransceiveLength, &command, deadline)) {
        return;
      }
      std::vector<uint8_t> response;
      const int32_t refused = refusal(false);
      status = refused == kScardSuccess ? session.Transceive(serial, command, &response) : refused;
      if (status != kScardSuccess || response.size() > kMaxResponseLength) {
        if (status == kScardSuccess) status = kScardInvalidParameter;
        response.clear();
      }
      if (refused != kScardSuccess) session.Release(serial);
      const ULONGLONG reply = GetTickCount64() + kExchangeMs;
      if (!Transfer(pipe, status, true, reply) || !SendBytes(pipe, response, reply)) return;
      if (refused != kScardSuccess) {
        AwaitAck(pipe);
        return;
      }
    } else if (op == kPresent || op == kRelease) {
      uint64_t serial = 0;
      if (!Transfer(pipe, serial, false, deadline)) return;
      if (op == kRelease) {
        session.Release(serial);
        status = kScardSuccess;
      } else {
        status = session.Present(serial);
      }
      if (!Transfer(pipe, status, true, deadline)) return;
    } else if (op == kStop) {
      status = kScardSuccess;
      if (Transfer(pipe, status, true, deadline)) AwaitAck(pipe);
      return;
    } else {
      return;  // not a command of this protocol
    }
  }
  // The policy refused (or the app went away): the session's destructor
  // releases the card, resetting it when it was held exclusively.
}

}  // namespace

std::unique_ptr<Session> OpenBrokeredSession(HANDLE pipe, uint32_t flags, int32_t* status) {
  *status = kBrokerLost;
  if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) return nullptr;
  if (!Nonblocking(pipe)) {
    CloseHandle(pipe);
    return nullptr;
  }
  const ULONGLONG deadline = GetTickCount64() + kExchangeMs;
  Hello hello{kBrokerMagic, kBrokerVersion, flags};
  int32_t answer = kBrokerLost;
  if (!Transfer(pipe, hello, true, deadline) || !Transfer(pipe, answer, false, deadline)) {
    CloseHandle(pipe);
    return nullptr;
  }
  if (answer != kScardSuccess) {
    uint8_t ack = kAck;
    Transfer(pipe, ack, true, GetTickCount64() + kAckMs);
    CloseHandle(pipe);
    // The reason binderd, the policy or the host gave, for the app's log.
    *status = answer == kAccessDenied || IsRefusal(answer) ? answer : kBrokerLost;
    return nullptr;
  }
  *status = kScardSuccess;
  return std::make_unique<BrokeredSession>(pipe);
}

void ServeBrokeredNfc(HANDLE pipe, Backend& backend, const ReaderPolicy& readers,
                      const BrokerPolicy& policy) {
  // Serve asks live() itself, so a process that is gone still gets the reason.
  if (Nonblocking(pipe)) Serve(pipe, backend, readers, policy);
  policy.finish();
}

int32_t QueryBrokeredReaderCount(HANDLE pipe, uint32_t* count) {
  *count = 0;
  if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) return kBrokerLost;
  int32_t status = kBrokerLost;
  ReaderCount reply{};
  // The broker starts the desktop host for this query: allow for its start.
  if (Nonblocking(pipe) && Transfer(pipe, reply, false, GetTickCount64() + kExchangeMs) &&
      reply.magic == kBrokerMagic && reply.version == kBrokerVersion &&
      reply.count <= kMaxReaderCount && (reply.status == kScardSuccess || reply.count == 0)) {
    status = reply.status;
    if (status == kScardSuccess) *count = reply.count;
    uint8_t ack = kAck;
    Transfer(pipe, ack, true, GetTickCount64() + kAckMs);
  }
  CloseHandle(pipe);
  return status;
}

int32_t CountBrokeredReaders(const std::function<HANDLE()>& open, uint32_t budget_ms,
                             uint32_t* count) {
  const ULONGLONG deadline = GetTickCount64() + budget_ms;
  int32_t status = QueryBrokeredReaderCount(open(), count);
  while (status == kBrokerLost && GetTickCount64() + kReaderCountRetryMs < deadline) {
    Sleep(kReaderCountRetryMs);
    status = QueryBrokeredReaderCount(open(), count);
  }
  return status;
}

void ServeBrokeredReaderCount(HANDLE pipe, Backend& backend, const ReaderPolicy& readers) {
  if (!Nonblocking(pipe)) return;
  std::vector<std::string> names;
  ReaderCount reply{kBrokerMagic, kBrokerVersion, ContactlessReaders(backend, readers, &names), 0};
  if (reply.status == kScardSuccess) {
    reply.count = static_cast<uint32_t>((std::min)(names.size(), static_cast<size_t>(kMaxReaderCount)));
  }
  if (Transfer(pipe, reply, true, GetTickCount64() + kExchangeMs)) AwaitAck(pipe);
}

}  // namespace gesher::devices::nfc
