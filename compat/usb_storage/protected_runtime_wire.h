// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gesher::usb_storage::runtime_wire {
inline constexpr uint32_t kMagic = 0x47525054;
inline constexpr uint32_t kVersion = 6;
inline constexpr uint32_t kMaximumPayload = 64 * 1024;
template <class Character>
inline bool ValidInstallationOwner(std::basic_string_view<Character> owner) {
  if (owner.size() != 36) return false;
  bool nonzero = false;
  for (size_t i = 0; i < owner.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (owner[i] != '-') return false;
    } else {
      if ((owner[i] < '0' || owner[i] > '9') && (owner[i] < 'a' || owner[i] > 'f')) return false;
      nonzero |= owner[i] != '0';
    }
  }
  return nonzero;
}
enum class Operation : uint32_t {
  kSpawn = 1, kStatus, kKill, kGrantBlock, kRevokeBlock, kInitialize, kSpawnCommand, kSignal,
  kUsbObservation, kArchiveLegacyKeys, kStopInstallation, kRevokeInstallation, kRestoreInstallation, kSpawnCompiler, kRetireInstallation,
  kEnrollFork, kPrepareIsolation, kCommitIsolation, kResolveDesktopProxy, kOpenControlPanel, kDesktopProcessAlive, kRefreshDesktopResources
};
// A route only. The service creates its first instance and authenticates the
// exact child object proven by the admitted parent; guessing the name grants
// neither a role nor a process registration.
inline std::wstring ForkLocator(uint32_t pid, uint64_t birth) {
  constexpr wchar_t digits[] = L"0123456789abcdef";
  std::wstring locator = LR"(\\.\pipe\gesher-private-binder-data-f04b0000)";
  for (int shift = 28; shift >= 0; shift -= 4) locator.push_back(digits[(pid >> shift) & 15]);
  for (int shift = 60; shift >= 0; shift -= 4) locator.push_back(digits[(birth >> shift) & 15]);
  return locator;
}
struct Request {
  uint32_t magic = kMagic;
  uint32_t version = kVersion;
  Operation operation{};
  uint32_t payload_bytes = 0;
  uint32_t pid = 0;
  uint32_t uid = 0;
  uint32_t target_sdk = 0;
  uint32_t flags = 0;
  uint64_t start_time = 0;
  uint64_t start_sequence = 0;
  uint32_t lifetime_milliseconds = 0;
  uint32_t reserved = 0;
  uint64_t standard_handles[3]{};
};
struct Reply {
  uint32_t magic = kMagic;
  uint32_t version = kVersion;
  uint32_t status = 0;
  uint32_t pid = 0;
  uint64_t start_time = 0;
  uint32_t exit_code = 0;
  uint32_t running = 0;
  uint32_t reserved = 0;
  uint32_t reserved2 = 0;
  uint32_t uid = 0;
  uint32_t gid = 0;
  uint64_t standard_handles[3]{};
  uint64_t block_pipe = 0;
  uint64_t block_gate = 0;
  uint64_t block_revoked = 0;
  uint64_t wait_handle = 0;
  uint32_t role = 0;
  uint32_t reserved3 = 0;
  uint64_t signal_section = 0;
  uint64_t signal_event = 0;
  uint64_t log_mutex = 0;
  uint64_t observation_section = 0;
  uint32_t observation_bytes = 0;
  uint32_t reserved4 = 0;
};
static_assert(sizeof(Request) == 80 && sizeof(Reply) == 152);

inline bool Append(std::vector<std::byte>* data, std::u16string_view text) {
  if (text.size() > 8192 || text.find(u'\0') != std::u16string_view::npos) return false;
  const auto size = static_cast<uint32_t>(text.size());
  const size_t bytes = sizeof(size) + text.size() * sizeof(char16_t);
  if (data->size() > kMaximumPayload - bytes) return false;
  const size_t previous = data->size();
  data->resize(previous + bytes);
  const auto encoded = std::span(*data).subspan(previous, bytes);
  std::memcpy(encoded.first<sizeof(size)>().data(), &size, sizeof(size));
  // A default-constructed empty view may have a null data pointer. Avoid
  // passing it to memcpy, even for a zero-byte payload.
  if (!text.empty()) {
    const auto payload = encoded.subspan<sizeof(size)>();
    std::memcpy(payload.data(), text.data(), payload.size());
  }
  return true;
}

class Reader {
 public:
  explicit Reader(const std::vector<std::byte>& data) : data_(data) {}
  bool Read(std::u16string* text) {
    if (offset_ > data_.size() || data_.size() - offset_ < sizeof(uint32_t)) return false;
    uint32_t count = 0;
    std::memcpy(&count, data_.data() + offset_, sizeof(count));
    offset_ += sizeof(count);
    if (count > 8192 || count > (data_.size() - offset_) / sizeof(char16_t)) return false;
    text->resize(count);
    std::memcpy(text->data(), data_.data() + offset_, count * sizeof(char16_t));
    offset_ += count * sizeof(char16_t);
    return text->find(u'\0') == std::u16string::npos;
  }
  bool empty() const { return offset_ == data_.size(); }
 private:
  const std::vector<std::byte>& data_;
  size_t offset_ = 0;
};

struct CodeArchive {
  std::u16string file, digest;
};
struct SpawnIdentity {
  std::u16string package, process, apk, digest, signer, installation;
  std::vector<CodeArchive> archives;
};
inline bool ReadArchiveSet(Reader& reader, std::vector<CodeArchive>* archives) {
  std::u16string count;
  if (!archives || !archives->empty() || !reader.Read(&count) || count.empty() || count.size() > 3 ||
      (count.size() > 1 && count.front() == u'0')) return false;
  size_t size = 0;
  for (char16_t c : count) {
    if (c < u'0' || c > u'9') return false;
    size = size * 10 + c - u'0';
  }
  if (!size || size > 128) return false;
  for (size_t i = 0; i < size; ++i) {
    CodeArchive archive;
    if (!reader.Read(&archive.file) || !reader.Read(&archive.digest) || archive.file.empty() ||
        archive.digest.size() != 64) return false;
    archives->push_back(std::move(archive));
  }
  return true;
}
inline bool AppendArchiveSet(std::vector<std::byte>* payload, const std::vector<CodeArchive>& archives) {
  if (archives.empty() || archives.size() > 128) return false;
  const auto count = std::to_wstring(archives.size());
  if (!Append(payload, std::u16string(count.begin(), count.end()))) return false;
  for (const auto& archive : archives)
    if (archive.file.empty() || archive.digest.size() != 64 || !Append(payload, archive.file) ||
        !Append(payload, archive.digest)) return false;
  return true;
}
inline bool ReadSpawnIdentity(Reader& reader, SpawnIdentity* identity) {
  return identity && reader.Read(&identity->package) && reader.Read(&identity->process) &&
      reader.Read(&identity->apk) && reader.Read(&identity->digest) && reader.Read(&identity->signer) &&
      reader.Read(&identity->installation) && ValidInstallationOwner(std::u16string_view(identity->installation)) &&
      ReadArchiveSet(reader, &identity->archives);
}
}  // namespace gesher::usb_storage::runtime_wire
