// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "protected_peer_role.h"

#include <cstddef>
#include <cstdint>
#include <array>
#include <algorithm>
#include <string_view>

namespace gesher::binder::bootstrap_wire {

constexpr wchar_t kPipePrefix[] = LR"(\\.\pipe\gesher-binder-authority-)";
constexpr size_t kLocatorHexDigits = 32;
constexpr wchar_t kAuthorityService[] = L"GesherUsbAuthority";
constexpr uint32_t kMagic = 0x31425047;  // GPB1
constexpr uint32_t kVersion = 4;
constexpr uint32_t kPipeClientAccess = 0x0012018b;

enum class Operation : uint32_t {
  kHello = 1,
  kReady = 2,
  kRegister = 3,
  kRevoke = 4,
  kTakeListener = 5,
  kRevokeInstallation = 6,
  kRestoreInstallation = 7,
};

enum class Role : uint32_t {
  kRegistration = 0,
  kListeners = 1,
  kDesktopMedia = 2,
};

using Installation = std::array<uint8_t, 16>;
using Package = std::array<char, 256>;
inline bool ValidPackage(const Package& package, bool required) {
  const auto end = std::find(package.begin(), package.end(), '\0');
  if (end == package.end() || !std::all_of(end, package.end(), [](char c) { return c == 0; })) return false;
  if (end == package.begin()) return !required;
  bool component = false;
  for (auto at = package.begin(); at != end; ++at) {
    const char c = *at;
    if (c == '.') { if (!component) return false; component = false; }
    else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
        (component && c >= '0' && c <= '9')) component = true;
    else return false;
  }
  return component;
}
inline bool HasInstallation(const Installation& owner) {
  return std::any_of(owner.begin(), owner.end(), [](uint8_t value) { return value != 0; });
}
// The authority supplies its verified canonical installation UUID. This is
// never decoded from an application request to the Binder endpoint.
inline bool ParseInstallation(std::wstring_view text, Installation* result) {
  if (!result || text.size() != 36) return false;
  Installation owner{}; size_t n = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (text[i] != L'-') return false;
      continue;
    }
    const wchar_t c = text[i];
    const int value = c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : -1;
    if (value < 0) return false;
    owner[n / 2] |= static_cast<uint8_t>(value << (n % 2 ? 0 : 4)); ++n;
  }
  if (!HasInstallation(owner)) return false;
  *result = owner; return true;
}

// All frames are fixed-size, little-endian. Read and write complete frames.
// Only binderd sends Hello, after authenticating the connected pipe server.
struct Hello {
  uint32_t magic;
  uint32_t version;
  Operation operation;
  Role role;
};
static_assert(sizeof(Hello) == 16);

// The authority sends Ready first, with all payload fields zero. Register
// and Revoke use a nonzero registration_id. Revoke has zero uid and handle
// and kClient role. Only Register can grant kContextManager.
// Register transfers a PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION
// | SYNCHRONIZE | READ_CONTROL process handle already duplicated into binderd.
// binderd owns and closes the transferred handle after consuming the frame.
// Once a send starts, the authority must abort the broker on I/O failure
// instead of closing the possibly reused target handle value.
struct Request {
  uint32_t magic;
  uint32_t version;
  Operation operation;
  uint32_t uid;
  uint64_t registration_id;
  uint64_t process_handle;
  PeerRole peer_role;
  uint32_t reserved;
  Installation installation{};
  Package package{};
};
static_assert(sizeof(Request) == 312);

// One reply to every accepted frame. status is a Win32 error code.
struct Reply {
  uint32_t magic;
  uint32_t version;
  uint32_t status;
  uint32_t reserved;
  uint64_t registration_id;
};
static_assert(sizeof(Reply) == 24);

// After the Ready acknowledgement on a listener connection, binderd sends
// one Take request and reads one reply at a time.
struct ListenerRequest {
  uint32_t magic;
  uint32_t version;
  Operation operation;
  uint32_t reserved;
};
static_assert(sizeof(ListenerRequest) == 16);

// Success transfers one disconnected synchronous server pipe handle already
// duplicated into binderd. An error reply has a zero listener_handle. The
// same transfer ownership rule as Register applies once the reply is sent.
struct ListenerReply {
  uint32_t magic;
  uint32_t version;
  uint32_t status;
  uint32_t reserved;
  uint64_t listener_handle;
};
static_assert(sizeof(ListenerReply) == 24);

}  // namespace gesher::binder::bootstrap_wire
