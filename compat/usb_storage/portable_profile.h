// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "private_device_control.h"
#include <functional>

namespace gesher::usb_storage {
struct PortableProfileSpec {
  // All private paths come from the enrolled authority realm. The desktop
  // profile is opened under the retained Windows desktop user's token.
  std::wstring desktop_profile, private_data, journal_directory;
  HANDLE desktop_token = nullptr, private_token = nullptr;
  PSID system_server_sid = nullptr;
  // Verified elevated administrator token of the requesting desktop process,
  // never a request flag. Choosing a first password can export existing private
  // data, so it needs the same consent boundary as private backup/migration.
  bool elevated_setup_consent = false;
  std::shared_ptr<PortableUnlockSecret> unlock;
  std::function<DWORD()> initial_migration;
  std::function<bool()> cancelled;
  std::function<void(const char*)> phase;
};
class PortableProfile final {
 public:
  // A null successful result means this is an ordinary installed profile.
  // No application may start until Open has completed authentication/recovery.
  static DWORD Open(const PortableProfileSpec&, std::unique_ptr<PortableProfile>*, PortableUnlockPrompt*);
  static DWORD CheckCommitted(const std::wstring& journal_directory);
  ~PortableProfile();
  PortableProfile(const PortableProfile&) = delete;
  PortableProfile& operator=(const PortableProfile&) = delete;
  // Stop and join every profile writer before calling this. A failed commit
  // preserves the prior portable snapshot and the recoverable private cache.
  DWORD Commit();
  const std::wstring& context() const;
  bool accepts_legacy_context() const;
 private:
  struct State;
  PortableProfile();
  std::unique_ptr<State> state_;
};
} // namespace gesher::usb_storage
