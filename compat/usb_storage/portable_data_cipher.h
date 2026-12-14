// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <span>
#include <cstddef>
#include <functional>
#include <array>
#include <memory>

namespace gesher::usb_storage {
// Cache only the password-derived key during an unlocked authority session.
// Destroying it erases the secret. Derivation is not proof of a correct password:
// the complete encrypted snapshot must authenticate before profile admission.
class PortableDataKey final {
 public:
  ~PortableDataKey();
  PortableDataKey(const PortableDataKey&) = delete;
  PortableDataKey& operator=(const PortableDataKey&) = delete;
 private:
  PortableDataKey() = default;
  std::array<BYTE, 32> salt_{}, secret_{};
  friend struct PortableDataCipherAccess;
};
DWORD CreatePortableDataKey(std::span<const std::byte> password, std::unique_ptr<PortableDataKey>* result);
DWORD DerivePortableDataKey(HANDLE encrypted_input, std::span<const std::byte> password,
    std::unique_ptr<PortableDataKey>* result);
// File-envelope primitive, not a profile export API. Callers retain both regular
// files, provide an empty output, and publish only after success. Decryption's
// output MUST be authority-private staging: a later failed chunk invalidates the
// entire output. Passwords are exact UTF-8 bytes, never command-line arguments.
DWORD EncryptPortableData(HANDLE input, HANDLE output, std::span<const std::byte> password);
DWORD DecryptPortableData(HANDLE input, HANDLE private_staging, std::span<const std::byte> password);
// Trusted authority archive callbacks. A source returns zero bytes only at EOF.
// A sink receives individually verified chunks; it must roll back its entire
// private generation if the final return status is not success.
using PortableDataSource = std::function<DWORD(std::span<std::byte>, size_t*)>;
using PortableDataSink = std::function<DWORD(std::span<const std::byte>)>;
DWORD EncryptPortableDataStream(HANDLE output, std::span<const std::byte> password, const PortableDataSource& source);
DWORD DecryptPortableDataStream(HANDLE input, std::span<const std::byte> password, const PortableDataSink& private_sink);
DWORD EncryptPortableDataStream(HANDLE output, const PortableDataKey& key, const PortableDataSource& source);
DWORD DecryptPortableDataStream(HANDLE input, const PortableDataKey& key, const PortableDataSink& private_sink);
}
