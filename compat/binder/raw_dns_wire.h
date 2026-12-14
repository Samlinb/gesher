// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>
namespace gesher::raw_dns {
constexpr uint32_t kVersion = 1, kMaxPacket = 65535, kMaxBudgetMs = 60000;
constexpr int32_t kNoNetwork = -10001, kIoError = -10002, kBadMessage = -10003;
struct Request {
  uint32_t version = kVersion, interface_index = 0, flags = 0, length = 0, budget_ms = 0;
};
struct Reply { int32_t error = 0; uint32_t length = 0; };
inline bool ValidHeader(const Request& request) {
  return request.version == kVersion && !(request.flags & ~7u) &&
      request.budget_ms && request.budget_ms <= kMaxBudgetMs &&
      request.length >= 12 && request.length <= kMaxPacket;
}
inline bool Valid(const Request& request, const uint8_t* packet, size_t size) {
  return ValidHeader(request) && request.length == size && packet && !(packet[2] & 0x80);
}
}  // namespace gesher::raw_dns
