// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <array>
#include <cstdint>
#include <cstddef>
namespace gesher::name_resolution {
constexpr size_t kNames = 1025, kServices = 257, kResults = 64, kAliases = 16;
constexpr int kOverflow = -10000;
enum class Kind : uint32_t { kForward = 1, kReverse, kHostName, kHostAddress };
struct Request {
  Kind kind{};
  uint32_t node_present = 0, service_present = 0, hints_present = 0, interface_index = 0;
  int32_t flags = 0, family = 0, type = 0, protocol = 0;
  uint32_t address_size = 0;
  alignas(8) struct { uint16_t family = 0; std::array<uint8_t, 126> bytes{}; } address;
  std::array<char, kNames> node{};
  std::array<char, kServices> service{};
};
struct Entry {
  int32_t family = 0, type = 0, protocol = 0;
  uint32_t address_size = 0;
  alignas(8) struct { uint16_t family = 0; std::array<uint8_t, 126> bytes{}; } address;
  std::array<char, kNames> canonical{};
};
struct Reply {
  int32_t error = 0;
  uint32_t count = 0, alias_count = 0;
  std::array<char, kNames> host{};
  std::array<char, kServices> service{};
  std::array<std::array<char, kNames>, kAliases> aliases{};
  std::array<Entry, kResults> entries{};
};
template<size_t N> inline bool Text(const std::array<char, N>& text) {
  size_t i = 0;
  while (i < N && text[i]) ++i;
  if (i == N) return false;
  while (i < N) if (text[i++]) return false;
  return true;
}
}  // namespace gesher::name_resolution
