// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

namespace gesher::binder {

enum class PeerRole : uint32_t {
  kClient = 0,
  kContextManager = 1,
  // The authority grants this only to the exact process it created for the
  // sealed Android system server. A claimed Android UID is not this role.
  kSystemServer = 2,
  // Fixed installed operator, created and pinned by the service. Never granted
  // to a caller-selected process or an application process.
  kOperator = 3,
};

constexpr bool IsAllowedPeerRole(uint32_t uid, PeerRole role) {
  constexpr uint32_t kAndroidSystemUid = 1000;
  return role == PeerRole::kClient || (role == PeerRole::kOperator && uid == 2000) ||
      ((role == PeerRole::kContextManager || role == PeerRole::kSystemServer) &&
       uid == kAndroidSystemUid);
}

}  // namespace gesher::binder
