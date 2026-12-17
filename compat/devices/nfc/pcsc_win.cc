// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Gesher (devices track, docs/decisions/0099-nfc-reader-mode-over-pcsc.md): the
// production Backend, Windows' smart-card service through winscard.dll.

#include "pcsc.h"

#include <windows.h>
#include <winscard.h>

#include <algorithm>
#include <cwchar>
#include <mutex>

namespace gesher::devices::nfc {

static_assert(kScardSuccess == SCARD_S_SUCCESS);
static_assert(kScardCancelled == static_cast<int32_t>(SCARD_E_CANCELLED));
static_assert(kScardInvalidParameter == static_cast<int32_t>(SCARD_E_INVALID_PARAMETER));
static_assert(kScardInsufficientBuffer == static_cast<int32_t>(SCARD_E_INSUFFICIENT_BUFFER));
static_assert(kScardUnknownReader == static_cast<int32_t>(SCARD_E_UNKNOWN_READER));
static_assert(kScardTimeout == static_cast<int32_t>(SCARD_E_TIMEOUT));
static_assert(kScardSharingViolation == static_cast<int32_t>(SCARD_E_SHARING_VIOLATION));
static_assert(kScardNoSmartcard == static_cast<int32_t>(SCARD_E_NO_SMARTCARD));
static_assert(kScardProtoMismatch == static_cast<int32_t>(SCARD_E_PROTO_MISMATCH));
static_assert(kScardReaderUnavailable == static_cast<int32_t>(SCARD_E_READER_UNAVAILABLE));
static_assert(kScardNoService == static_cast<int32_t>(SCARD_E_NO_SERVICE));
static_assert(kScardServiceStopped == static_cast<int32_t>(SCARD_E_SERVICE_STOPPED));
static_assert(kScardNoReadersAvailable == static_cast<int32_t>(SCARD_E_NO_READERS_AVAILABLE));
static_assert(kScardCommDataLost == static_cast<int32_t>(SCARD_E_COMM_DATA_LOST));
static_assert(kScardUnresponsiveCard == static_cast<int32_t>(SCARD_W_UNRESPONSIVE_CARD));
static_assert(kScardRemovedCard == static_cast<int32_t>(SCARD_W_REMOVED_CARD));
static_assert(kScardResetCard == static_cast<int32_t>(SCARD_W_RESET_CARD));
static_assert(kStateChanged == SCARD_STATE_CHANGED && kStateUnknown == SCARD_STATE_UNKNOWN &&
              kStateUnavailable == SCARD_STATE_UNAVAILABLE && kStateEmpty == SCARD_STATE_EMPTY &&
              kStatePresent == SCARD_STATE_PRESENT && kStateExclusive == SCARD_STATE_EXCLUSIVE &&
              kStateInUse == SCARD_STATE_INUSE && kStateMute == SCARD_STATE_MUTE);

namespace {

std::wstring Wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring out(n > 0 ? n : 0, L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], n);
  return out;
}

std::string Utf8(const wchar_t* s, size_t length) {
  if (length == 0) return std::string();
  const int n = WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(length), nullptr, 0, nullptr,
                                    nullptr);
  std::string out(n > 0 ? n : 0, '\0');
  if (n > 0) {
    WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(length), &out[0], n, nullptr, nullptr);
  }
  return out;
}

class WinScard final : public Backend {
 public:
  int32_t ListReaders(std::vector<std::string>* readers) override {
    readers->clear();
    SCARDCONTEXT context = 0;
    int32_t rc = Context(&context);
    if (rc != kScardSuccess) return rc;
    DWORD chars = 0;
    rc = static_cast<int32_t>(SCardListReadersW(context, nullptr, nullptr, &chars));
    if (rc == kScardSuccess && chars > 0) {
      std::wstring buffer(chars, L'\0');
      rc = static_cast<int32_t>(SCardListReadersW(context, nullptr, &buffer[0], &chars));
      for (size_t i = 0; rc == kScardSuccess && i < buffer.size() && buffer[i] != L'\0';) {
        const size_t length = wcsnlen(&buffer[i], buffer.size() - i);
        readers->push_back(Utf8(&buffer[i], length));
        i += length + 1;
      }
    }
    Forget(rc);
    return rc;
  }

  int32_t WaitForChange(std::vector<ReaderState>* states, uint32_t timeout_ms) override {
    SCARDCONTEXT context = 0;
    int32_t rc = Context(&context);
    if (rc != kScardSuccess) return rc;
    std::vector<std::wstring> names;
    names.reserve(states->size());
    std::vector<SCARD_READERSTATEW> native(states->size());
    for (size_t i = 0; i < states->size(); ++i) {
      names.push_back(Wide((*states)[i].reader));
      native[i].szReader = names.back().c_str();
      native[i].dwCurrentState = (*states)[i].current;
    }
    rc = static_cast<int32_t>(SCardGetStatusChangeW(
        context, timeout_ms == UINT32_MAX ? INFINITE : timeout_ms, native.data(),
        static_cast<DWORD>(native.size())));
    for (size_t i = 0; i < states->size(); ++i) {
      (*states)[i].event = native[i].dwEventState;
      // The ATR the service reports for a present card, without connecting.
      const DWORD length = std::min<DWORD>(native[i].cbAtr, sizeof(native[i].rgbAtr));
      (*states)[i].atr.assign(native[i].rgbAtr, native[i].rgbAtr + length);
    }
    Forget(rc);
    return rc;
  }

  void Cancel() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context_ != 0) SCardCancel(context_);
  }

  int32_t Connect(const std::string& reader, Share share, CardHandle* card,
                  std::vector<uint8_t>* atr, Protocol* protocol) override {
    *card = 0;
    atr->clear();
    SCARDCONTEXT context = 0;
    int32_t rc = Context(&context);
    if (rc != kScardSuccess) return rc;
    SCARDHANDLE handle = 0;
    DWORD active = 0;
    rc = static_cast<int32_t>(SCardConnectW(context, Wide(reader).c_str(),
                                            share == Share::kShared ? SCARD_SHARE_SHARED
                                                                    : SCARD_SHARE_EXCLUSIVE,
                                            SCARD_PROTOCOL_T0 | SCARD_PROTOCOL_T1, &handle,
                                            &active));
    if (rc != kScardSuccess) {
      Forget(rc);
      return rc;
    }
    BYTE bytes[SCARD_ATR_LENGTH] = {};
    DWORD length = sizeof(bytes);
    DWORD state = 0;
    rc = static_cast<int32_t>(SCardStatusW(handle, nullptr, nullptr, &state, &active, bytes,
                                           &length));
    if (rc == kScardSuccess && active != SCARD_PROTOCOL_T0 && active != SCARD_PROTOCOL_T1) {
      rc = kScardProtoMismatch;
    }
    if (rc != kScardSuccess) {
      SCardDisconnect(handle, SCARD_LEAVE_CARD);
      return rc;
    }
    atr->assign(bytes, bytes + length);
    *protocol = active == SCARD_PROTOCOL_T0 ? Protocol::kT0 : Protocol::kT1;
    *card = static_cast<CardHandle>(handle);
    return kScardSuccess;
  }

  int32_t Transmit(CardHandle card, Protocol protocol, const std::vector<uint8_t>& command,
                   std::vector<uint8_t>* response) override {
    response->assign(65538, 0);  // the longest extended-length answer and SW1 SW2
    DWORD length = static_cast<DWORD>(response->size());
    const int32_t rc = static_cast<int32_t>(SCardTransmit(
        static_cast<SCARDHANDLE>(card), protocol == Protocol::kT0 ? SCARD_PCI_T0 : SCARD_PCI_T1,
        command.data(), static_cast<DWORD>(command.size()), nullptr, response->data(), &length));
    response->resize(rc == kScardSuccess ? length : 0);
    return rc;
  }

  int32_t BeginTransaction(CardHandle card) override {
    return static_cast<int32_t>(SCardBeginTransaction(static_cast<SCARDHANDLE>(card)));
  }

  void EndTransaction(CardHandle card) override {
    SCardEndTransaction(static_cast<SCARDHANDLE>(card), SCARD_LEAVE_CARD);
  }

  int32_t Status(CardHandle card) override {
    DWORD state = 0, protocol = 0, length = 0;
    return static_cast<int32_t>(SCardStatusW(static_cast<SCARDHANDLE>(card), nullptr, nullptr,
                                             &state, &protocol, nullptr, &length));
  }

  void Disconnect(CardHandle card, bool reset) override {
    SCardDisconnect(static_cast<SCARDHANDLE>(card), reset ? SCARD_RESET_CARD : SCARD_LEAVE_CARD);
  }

 private:
  // One context for the backend's lifetime, re-established after the service
  // restarts (Windows stops SCardSvr when the last reader is removed).
  int32_t Context(SCARDCONTEXT* context) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context_ == 0) {
      const int32_t rc =
          static_cast<int32_t>(SCardEstablishContext(SCARD_SCOPE_USER, nullptr, nullptr, &context_));
      if (rc != kScardSuccess) {
        context_ = 0;
        return rc;
      }
    }
    *context = context_;
    return kScardSuccess;
  }

  void Forget(int32_t rc) {
    if (rc != kScardServiceStopped && rc != kScardNoService) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (context_ != 0) SCardReleaseContext(context_);
    context_ = 0;
  }

  std::mutex mutex_;
  SCARDCONTEXT context_ = 0;
};

}  // namespace

Backend& WinScardBackend() {
  static WinScard* backend = new WinScard();
  return *backend;
}

}  // namespace gesher::devices::nfc
