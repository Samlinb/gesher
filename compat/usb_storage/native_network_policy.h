// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../binder/loopback_relay.h"
#include "../binder/network_grants.h"
#include <memory>
#include <string>
#include <windows.h>

namespace gesher::usb_storage {
// Owns service-side WFP restrictions for native Windows clients (Chromium does
// not use Gesher's POSIX socket API). Rules are committed before network
// capabilities are given to a process and remain after a service crash.
class NativeNetworkPolicy {
public:
  static DWORD Create(PSID package, PSID private_user, const std::wstring& broker_image,
                      network_policy::Grants grants, HANDLE job,
                      std::unique_ptr<NativeNetworkPolicy> *result);
  ~NativeNetworkPolicy();
  static DWORD OwnEndpoint(PSID package,
                           const loopback_relay::Endpoint &endpoint,
                           bool stream, bool acquired);
  // Call only after the authority has stopped every process of this exact
  // installation/profile. Stale crash rules otherwise intentionally remain.
  static DWORD Retire(PSID package);
  NativeNetworkPolicy(const NativeNetworkPolicy &) = delete;
  NativeNetworkPolicy &operator=(const NativeNetworkPolicy &) = delete;

private:
  struct State;
  explicit NativeNetworkPolicy(std::shared_ptr<State> state);
  std::shared_ptr<State> state_;
};
} // namespace gesher::usb_storage
