// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// Gesher (devices track, docs/decisions/0099-nfc-reader-mode-over-pcsc.md): see
// nfc_session.h.

#include "nfc_session.h"

#include <chrono>
#include <thread>

namespace gesher::devices::nfc {
namespace {

std::string_view Trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
    text.remove_suffix(1);
  }
  return text;
}

bool Printable(std::string_view name) {
  for (char c : name) {
    if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) return false;
  }
  return !name.empty();
}

}  // namespace

ReaderPolicy ParseReaderMarkings(std::string_view text) {
  ReaderPolicy policy;
  if (text.size() > kMaxMarkingsText) return policy;
  if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
  size_t count = 0;
  while (!text.empty() && count < kMaxMarkings) {
    const size_t end = text.find_first_of("\n|");
    const std::string_view entry = Trim(text.substr(0, end));
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    if (entry.size() < 2 || (entry[0] != '+' && entry[0] != '-')) continue;
    const std::string_view name = entry.substr(1);
    if (!Printable(name)) continue;
    (entry[0] == '+' ? policy.nfc : policy.not_nfc).emplace_back(name);
    ++count;
  }
  return policy;
}

bool MarksNoNfcReader(std::string_view markings) {
  if (!ParseReaderMarkings(markings).nfc.empty()) return false;
  std::string text;
  text.reserve(markings.size());
  for (size_t i = 0; i < markings.size(); ++i) {
    if (markings[i] == '\r') continue;
    if (markings.compare(i, 3, "\xEF\xBB\xBF") == 0) {
      i += 2;
      continue;
    }
    text.push_back(markings[i]);
  }
  std::string_view rest = text;
  while (!rest.empty()) {
    const size_t end = rest.find_first_of("\n|");
    const std::string_view entry = Trim(rest.substr(0, end));
    if (entry.size() >= 2 && entry[0] == '+') return false;
    rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);
  }
  return true;
}

DirectSession::DirectSession(Backend& backend, ReaderPolicy policy, uint32_t flags,
                             uint32_t exclusive_wait_ms)
    : reader_(backend, std::move(policy), Share::kExclusive, /*shared_fallback=*/true,
              exclusive_wait_ms),
      polls_((flags & (kFlagNfcA | kFlagNfcB)) != 0) {}

DirectSession::~DirectSession() {
  std::lock_guard<std::mutex> lock(mutex_);
  reader_.Release(&current_);
}

int32_t DirectSession::NextTag(uint32_t timeout_ms, TagInfo* info) {
  *info = TagInfo{};
  if (!polls_) {
    // Only technologies PC/SC readers do not expose were asked for: nothing
    // is polled, so nothing is found.
    std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
    return kScardTimeout;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (current_.card != 0 && reader_.Present(current_) != kScardSuccess) reader_.Release(&current_);
  }
  Tag tag;
  const int32_t rc = reader_.NextTag(timeout_ms, &tag);
  if (rc != kScardSuccess) return rc;
  std::lock_guard<std::mutex> lock(mutex_);
  // A newer card replaces the held one: that card left the field.
  reader_.Release(&current_);
  current_ = std::move(tag);
  info->serial = current_.serial;
  info->type = current_.atr.type;
  // An identifier longer than any UID is not one: report none rather than
  // pass on bytes that are not an identifier.
  if (current_.id.size() <= kMaxIdLength) info->id = current_.id;
  if (current_.atr.type == CardType::kIso14443_4 &&
      current_.atr.historical.size() <= kMaxHistoricalLength) {
    info->historical = current_.atr.historical;
  }
  return kScardSuccess;
}

int32_t DirectSession::Transceive(uint64_t serial, const std::vector<uint8_t>& command,
                                  std::vector<uint8_t>* response) {
  response->clear();
  std::lock_guard<std::mutex> lock(mutex_);
  if (serial == 0 || current_.card == 0 || serial != current_.serial) return kScardRemovedCard;
  return reader_.Transceive(current_, command, response);
}

int32_t DirectSession::Present(uint64_t serial) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (serial == 0 || current_.card == 0 || serial != current_.serial) return kScardRemovedCard;
  return reader_.Present(current_);
}

void DirectSession::Release(uint64_t serial) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (serial != 0 && serial == current_.serial) reader_.Release(&current_);
}

bool DirectSession::HeldShared() {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_.card != 0 && current_.share == Share::kShared;
}

bool DirectSession::HoldsTag() {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_.card != 0;
}

int32_t ContactlessReaders(Backend& backend, const ReaderPolicy& policy,
                           std::vector<std::string>* readers) {
  TagReader reader(backend, policy);
  return reader.ContactlessReaders(readers);
}

}  // namespace gesher::devices::nfc
