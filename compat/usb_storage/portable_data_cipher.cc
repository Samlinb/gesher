// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "portable_data_cipher.h"
#include <bcrypt.h>
#include <array>
#include <algorithm>
#include <cstring>
#include <new>
#include <vector>

namespace gesher::usb_storage {
struct PortableDataCipherAccess {
  static std::unique_ptr<PortableDataKey> Make() { return std::unique_ptr<PortableDataKey>(new PortableDataKey); }
  static auto& Salt(PortableDataKey& key) { return key.salt_; }
  static const auto& Salt(const PortableDataKey& key) { return key.salt_; }
  static auto& Secret(PortableDataKey& key) { return key.secret_; }
  static const auto& Secret(const PortableDataKey& key) { return key.secret_; }
};
PortableDataKey::~PortableDataKey() { SecureZeroMemory(secret_.data(), secret_.size()); }
namespace {
constexpr DWORD kChunk = 1024 * 1024, kIterations = 600000;
constexpr ULONGLONG kMaximum = 512ULL << 30;
struct Failure { DWORD status; };
void Need(bool value, DWORD error = ERROR_INVALID_DATA) { if (!value) throw Failure{error}; }
void Win(BOOL value) { if (!value) throw Failure{GetLastError()}; }
void Crypto(NTSTATUS status) { Need(status >= 0, ERROR_ENCRYPTION_FAILED); }
struct Secret {
  std::vector<BYTE> bytes;
  explicit Secret(size_t size) : bytes(size) {}
  ~Secret() { if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size()); }
};
struct Algorithm {
  BCRYPT_ALG_HANDLE value = nullptr;
  ~Algorithm() { if (value) BCryptCloseAlgorithmProvider(value, 0); }
};
struct Key {
  BCRYPT_KEY_HANDLE value = nullptr;
  ~Key() { if (value) BCryptDestroyKey(value); }
};
// Explicit little-endian fields; no native structure, padding or pointer is
// serialized. The complete header and frame are authenticated by every tag.
using Header = std::array<BYTE, 96>;
using Frame = std::array<BYTE, 12>;
void Put(BYTE* destination, DWORD value) {
  for (unsigned i = 0; i != 4; ++i) destination[i] = static_cast<BYTE>(value >> (8 * i));
}
DWORD Get(const BYTE* source) {
  DWORD value = 0; for (unsigned i = 0; i != 4; ++i) value |= DWORD(source[i]) << (8 * i); return value;
}
void Read(HANDLE file, void* data, DWORD size) {
  auto* at = static_cast<BYTE*>(data);
  while (size) { DWORD count = 0; Win(ReadFile(file, at, size, &count, nullptr));
    Need(count != 0, ERROR_HANDLE_EOF); at += count; size -= count; }
}
void Write(HANDLE file, const void* data, DWORD size) {
  const auto* at = static_cast<const BYTE*>(data);
  while (size) { DWORD count = 0; Win(WriteFile(file, at, size, &count, nullptr));
    Need(count != 0, ERROR_WRITE_FAULT); at += count; size -= count; }
}
void Files(HANDLE input, HANDLE output, ULONGLONG* size) {
  FILE_ID_INFO source{}, destination{};
  for (HANDLE file : {input, output}) {
    BY_HANDLE_FILE_INFORMATION info{};
    Need(file && file != INVALID_HANDLE_VALUE && GetFileType(file) == FILE_TYPE_DISK, ERROR_INVALID_HANDLE);
    Win(GetFileInformationByHandle(file, &info));
    Need(!(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        info.nNumberOfLinks == 1, ERROR_ACCESS_DENIED);
    LARGE_INTEGER zero{}; Win(SetFilePointerEx(file, zero, nullptr, FILE_BEGIN));
  }
  Win(GetFileInformationByHandleEx(input, FileIdInfo, &source, sizeof(source)));
  Win(GetFileInformationByHandleEx(output, FileIdInfo, &destination, sizeof(destination)));
  Need(source.VolumeSerialNumber != destination.VolumeSerialNumber ||
      std::memcmp(source.FileId.Identifier, destination.FileId.Identifier, 16), ERROR_INVALID_PARAMETER);
  LARGE_INTEGER length{}; Win(GetFileSizeEx(output, &length)); Need(length.QuadPart == 0, ERROR_ALREADY_EXISTS);
  Win(GetFileSizeEx(input, &length)); Need(length.QuadPart >= 0);
  *size = static_cast<ULONGLONG>(length.QuadPart);
}
void Validate(const Header& header) {
  Need(!std::memcmp(header.data(), "GSHRPV02", 8) && Get(header.data() + 8) == 2 &&
      Get(header.data() + 12) == kIterations && Get(header.data() + 16) == kChunk && Get(header.data() + 20) == 0);
}
void DeriveMaster(std::span<const std::byte> password, PortableDataKey& master) {
  Need(!password.empty() && password.size() <= 4096, ERROR_INVALID_PARAMETER);
  Algorithm hash;
  Crypto(BCryptOpenAlgorithmProvider(&hash.value, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG));
  Crypto(BCryptDeriveKeyPBKDF2(hash.value, reinterpret_cast<PUCHAR>(const_cast<std::byte*>(password.data())),
      static_cast<ULONG>(password.size()), PortableDataCipherAccess::Salt(master).data(), 32,
      kIterations, PortableDataCipherAccess::Secret(master).data(), 32, 0));
}
void Derive(const Header& header, const PortableDataKey& master, Algorithm& aes, Key& key) {
  Need(std::equal(PortableDataCipherAccess::Salt(master).begin(),
      PortableDataCipherAccess::Salt(master).end(), header.begin() + 24), ERROR_INVALID_PASSWORD);
  Algorithm hash;
  Crypto(BCryptOpenAlgorithmProvider(&hash.value, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG));
  constexpr char domain[] = "Gesher portable data snapshot key v2";
  std::array<BYTE, sizeof(domain) - 1 + 32> info{};
  std::memcpy(info.data(), domain, sizeof(domain) - 1);
  std::copy_n(header.data() + 64, 32, info.data() + sizeof(domain) - 1);
  Secret material(32);
  Crypto(BCryptHash(hash.value, const_cast<PUCHAR>(PortableDataCipherAccess::Secret(master).data()), 32,
      info.data(), static_cast<ULONG>(info.size()), material.bytes.data(), 32));
  Crypto(BCryptOpenAlgorithmProvider(&aes.value, BCRYPT_AES_ALGORITHM, nullptr, 0));
  Crypto(BCryptSetProperty(aes.value, BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
      sizeof(BCRYPT_CHAIN_MODE_GCM), 0));
  Crypto(BCryptGenerateSymmetricKey(aes.value, &key.value, nullptr, 0, material.bytes.data(), 32, 0));
}
void Transform(bool encrypt, const Header& header, const Frame& frame, Key& key,
    BYTE* input, BYTE* output, DWORD size, std::array<BYTE, 16>& tag) {
  std::array<BYTE, 12> nonce{};
  std::copy_n(header.data() + 56, 8, nonce.data()); std::copy_n(frame.data(), 4, nonce.data() + 8);
  std::array<BYTE, 108> aad{};
  std::copy(header.begin(), header.end(), aad.begin()); std::copy(frame.begin(), frame.end(), aad.begin() + header.size());
  BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth; BCRYPT_INIT_AUTH_MODE_INFO(auth);
  auth.pbNonce = nonce.data(); auth.cbNonce = static_cast<ULONG>(nonce.size());
  auth.pbAuthData = aad.data(); auth.cbAuthData = static_cast<ULONG>(aad.size());
  auth.pbTag = tag.data(); auth.cbTag = static_cast<ULONG>(tag.size());
  ULONG produced = 0;
  const auto function = encrypt ? BCryptEncrypt : BCryptDecrypt;
  const NTSTATUS status = function(key.value, input, size, &auth, nullptr, 0, output, size, &produced, 0);
  Need(status >= 0, encrypt ? ERROR_ENCRYPTION_FAILED : ERROR_INVALID_PASSWORD);
  Need(produced == size);
}
DWORD Run(bool encrypt, HANDLE input, HANDLE output, std::span<const std::byte> password,
    const PortableDataSource* source = nullptr, const PortableDataSink* sink = nullptr,
    const PortableDataKey* cached = nullptr) try {
  ULONGLONG input_size = 0;
  if (source || sink) {
    Need((source && encrypt && bool(*source)) || (sink && !encrypt && bool(*sink)), ERROR_INVALID_PARAMETER);
    const HANDLE file = source ? output : input;
    BY_HANDLE_FILE_INFORMATION info{}; LARGE_INTEGER size{}, zero{};
    Need(file && file != INVALID_HANDLE_VALUE && GetFileType(file) == FILE_TYPE_DISK, ERROR_INVALID_HANDLE);
    Win(GetFileInformationByHandle(file, &info));
    Need(!(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        info.nNumberOfLinks == 1, ERROR_ACCESS_DENIED);
    Win(GetFileSizeEx(file, &size)); Need(size.QuadPart >= 0);
    if (source) Need(size.QuadPart == 0, ERROR_ALREADY_EXISTS);
    else input_size = static_cast<ULONGLONG>(size.QuadPart);
    Win(SetFilePointerEx(file, zero, nullptr, FILE_BEGIN));
  } else Files(input, output, &input_size);
  Need(input_size <= kMaximum + (kMaximum / kChunk + 1) * 28 + sizeof(Header), ERROR_FILE_TOO_LARGE);
  Header header{};
  if (encrypt) {
    Need(input_size <= kMaximum, ERROR_FILE_TOO_LARGE);
    std::memcpy(header.data(), "GSHRPV02", 8);
    Put(header.data() + 8, 2); Put(header.data() + 12, kIterations); Put(header.data() + 16, kChunk);
    Crypto(BCryptGenRandom(nullptr, header.data() + 24, 72, BCRYPT_USE_SYSTEM_PREFERRED_RNG));
    if (cached) std::copy(PortableDataCipherAccess::Salt(*cached).begin(), PortableDataCipherAccess::Salt(*cached).end(), header.begin() + 24);
  } else {
    Read(input, header.data(), static_cast<DWORD>(header.size()));
    Validate(header);
  }
  std::unique_ptr<PortableDataKey> derived;
  if (!cached) {
    derived = PortableDataCipherAccess::Make();
    std::copy_n(header.data() + 24, 32, PortableDataCipherAccess::Salt(*derived).data());
    DeriveMaster(password, *derived); cached = derived.get();
  }
  Algorithm aes; Key key; Derive(header, *cached, aes, key);
  if (encrypt) Write(output, header.data(), static_cast<DWORD>(header.size()));
  Secret plain(kChunk); std::vector<BYTE> cipher(kChunk);
  ULONGLONG total = 0;
  bool source_done = false;
  for (DWORD sequence = 0;; ++sequence) {
    Need(sequence <= kMaximum / kChunk + 1, ERROR_FILE_TOO_LARGE);
    Frame frame{}; DWORD count = 0; bool final = false;
    if (encrypt) {
      if (source) {
        while (count < kChunk && !source_done) {
          size_t read = 0;
          const DWORD status = (*source)({reinterpret_cast<std::byte*>(plain.bytes.data() + count), kChunk - count}, &read);
          Need(status == ERROR_SUCCESS, status); Need(read <= kChunk - count);
          source_done = read == 0; count += static_cast<DWORD>(read);
        }
        Need(total <= kMaximum - count, ERROR_FILE_TOO_LARGE);
      } else {
        count = static_cast<DWORD>(std::min<ULONGLONG>(kChunk, input_size - total));
        if (count) Read(input, plain.bytes.data(), count);
      }
      final = count == 0;
      Put(frame.data(), sequence); Put(frame.data() + 4, count); Put(frame.data() + 8, final ? 1 : 0);
    } else {
      Read(input, frame.data(), static_cast<DWORD>(frame.size()));
      count = Get(frame.data() + 4); final = Get(frame.data() + 8) == 1;
      Need(Get(frame.data()) == sequence && count <= kChunk && Get(frame.data() + 8) <= 1 &&
          (final ? count == 0 : count != 0) && total <= kMaximum - count);
      if (count) Read(input, cipher.data(), count);
    }
    std::array<BYTE, 16> tag{};
    if (!encrypt) Read(input, tag.data(), static_cast<DWORD>(tag.size()));
    Transform(encrypt, header, frame, key, encrypt ? plain.bytes.data() : cipher.data(),
        encrypt ? cipher.data() : plain.bytes.data(), count, tag);
    if (encrypt) { Write(output, frame.data(), static_cast<DWORD>(frame.size()));
      Write(output, cipher.data(), count); Write(output, tag.data(), static_cast<DWORD>(tag.size())); }
    else if (sink) {
      if (count) { const DWORD status = (*sink)({reinterpret_cast<const std::byte*>(plain.bytes.data()), count}); Need(status == ERROR_SUCCESS, status); }
    } else Write(output, plain.bytes.data(), count);
    SecureZeroMemory(plain.bytes.data(), count); total += count;
    if (final) break;
  }
  if (!source) { BYTE extra = 0; DWORD extra_count = 0;
    Win(ReadFile(input, &extra, 1, &extra_count, nullptr)); Need(extra_count == 0); }
  if (!sink) Win(FlushFileBuffers(output)); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.status; }
  catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
}
DWORD CreatePortableDataKey(std::span<const std::byte> password, std::unique_ptr<PortableDataKey>* result) try {
  Need(result && !*result, ERROR_INVALID_PARAMETER);
  auto key = PortableDataCipherAccess::Make();
  Crypto(BCryptGenRandom(nullptr, PortableDataCipherAccess::Salt(*key).data(), 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG));
  DeriveMaster(password, *key); *result = std::move(key); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.status; }
  catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
DWORD DerivePortableDataKey(HANDLE input, std::span<const std::byte> password, std::unique_ptr<PortableDataKey>* result) try {
  Need(result && !*result, ERROR_INVALID_PARAMETER);
  LARGE_INTEGER zero{}; Win(SetFilePointerEx(input, zero, nullptr, FILE_BEGIN));
  Header header{}; Read(input, header.data(), static_cast<DWORD>(header.size())); Validate(header);
  auto key = PortableDataCipherAccess::Make();
  std::copy_n(header.data() + 24, 32, PortableDataCipherAccess::Salt(*key).data());
  DeriveMaster(password, *key); *result = std::move(key); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.status; }
  catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
DWORD EncryptPortableData(HANDLE input, HANDLE output, std::span<const std::byte> password) { return Run(true, input, output, password); }
DWORD DecryptPortableData(HANDLE input, HANDLE output, std::span<const std::byte> password) { return Run(false, input, output, password); }
DWORD EncryptPortableDataStream(HANDLE output, std::span<const std::byte> password, const PortableDataSource& source) { return Run(true, nullptr, output, password, &source); }
DWORD DecryptPortableDataStream(HANDLE input, std::span<const std::byte> password, const PortableDataSink& sink) { return Run(false, input, nullptr, password, nullptr, &sink); }
DWORD EncryptPortableDataStream(HANDLE output, const PortableDataKey& key, const PortableDataSource& source) { return Run(true, nullptr, output, {}, &source, nullptr, &key); }
DWORD DecryptPortableDataStream(HANDLE input, const PortableDataKey& key, const PortableDataSink& sink) { return Run(false, input, nullptr, {}, nullptr, &sink, &key); }
}
