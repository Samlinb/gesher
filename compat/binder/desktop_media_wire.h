// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../posix/include/gesher/capture_policy.h"
#include <cstdint>
#include <array>
#include "loopback_relay.h"
namespace gesher::binder::desktop_media_wire {
constexpr uint32_t kMagic = 0x314d4447, kVersion = 2;
enum class Kind : uint32_t {
  kCamera = 1, kCapture = 2, kRender = 3, kNetworkEndpoint = 4,
  kFilesystem = 5, kRedeemFilesystemHandle = 6,
  kInspectFileSeals = 7,
  // NFC reader mode (docs/decisions/0099-nfc-reader-mode-over-pcsc.md).
  kNfc = 8,
};
struct Request {
  uint32_t magic = kMagic, version = kVersion;
  Kind kind{};
  uint32_t info_only = 0;
  uint64_t data_handle = 0, policy_handle = 0, controls_handle = 0;
  uint32_t owner = 0, label_chars = 0;
  std::array<char16_t, 120> label{};
  std::array<uint8_t, SECURITY_MAX_SID_SIZE> package_sid{};
  loopback_relay::Endpoint endpoint{};
  uint32_t stream = 0, acquired = 0;
};
struct Reply {
  // Only kInspectFileSeals uses reserved, for its scalar EA seal bits. Every
  // other operation requires zero; inspection never returns a native handle.
  uint32_t magic = kMagic, version = kVersion, status = 0, reserved = 0;
  uint64_t process_handle = 0;
};
enum class Check : uint32_t { kLive = 1, kMicrophone, kCameraStart, kCameraCheck, kCameraFinish, kSessionVolume,
  kNfcStart, kNfcCheck, kNfcFinish };
struct Policy {
  uint32_t magic = kMagic;
  Check check{};
  capture_policy::Attribution attribution{};
  int32_t stream = 0;
  float volume = 0;
  uint32_t muted = 0;
};
}
