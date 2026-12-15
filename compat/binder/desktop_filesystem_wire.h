// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
namespace gesher::binder::desktop_filesystem_wire {
constexpr uint32_t kMagic = 0x31534647, kVersion = 1, kMaxArguments = 256,
                   kMaxUnits = 32768, kMaxStrings = 65536,
                   kMaxReplyUnits = 8 * 1024 * 1024;
enum Operation : uint32_t {
  kStat = 1,
  kList,
  kCreate,
  kMove,
  kDelete,
  kSame,
  kOpen,
  kPick,
  kFrame,
  kOpenUrl,
  kUrlHandler,
  kPcRooted,
  kLocationStatus,
  kLocationFix
};
struct Request {
  uint32_t magic = kMagic, version = kVersion, operation = 0, flags = 0,
           count = 0;
};
struct Reply {
  uint32_t magic = kMagic, version = kVersion, status = 0, count = 0;
  uint64_t file = 0;
};
struct Ack {
  uint32_t magic = kMagic, version = kVersion;
};
} // namespace gesher::binder::desktop_filesystem_wire
