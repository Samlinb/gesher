// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "shared_storage_broker.h"
#include <algorithm>
#include <bcrypt.h>
#include <charconv>
#include <cstring>
#include <limits>
#include <map>
#include <string_view>

namespace gesher::package_resources_broker {
namespace wire = rooted_storage_wire;
namespace rooted = rooted_storage;
using binder_peer::OwnedHandle;
using binder_peer::Peer;

inline constexpr size_t kPolicyLimit = 8 * 1024 * 1024;
inline constexpr size_t kArchiveLimit = 128;
// Kept outside standalone roots and installed shared/PC areas.
inline constexpr uint32_t kArea = wire::kInstalledResources;

struct Archive {
  uint32_t volume = 0;
  uint64_t file_id = 0, size = 0;
  std::string digest;
};
struct Policy {
  std::string package, owner, generation, authorization;
  uint32_t uid = 0;
  std::wstring directory;
  std::map<std::wstring, Archive> archives;
};

inline bool Identifier(std::string_view value) {
  if (value.size() != 36) return false;
  for (size_t i = 0; i < value.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (value[i] != '-') return false;
    } else if (!((value[i] >= '0' && value[i] <= '9') || (value[i] >= 'a' && value[i] <= 'f'))) return false;
  }
  return value != "00000000-0000-0000-0000-000000000000";
}
template<class T> inline bool Number(std::string_view value, T* result) {
  if (value.empty() || (value.size() > 1 && value.front() == '0')) return false;
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), *result);
  return parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size();
}
inline bool Hex(std::string_view value) {
  return !value.empty() && std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}
inline bool Leaf(std::wstring_view value) {
  if (value.empty() || value.size() > 255 || value == L"." || value == L".." ||
      value.back() == L'.' || value.back() == L' ') return false;
  return std::none_of(value.begin(), value.end(), [](wchar_t c) {
    return c < 32 || c == L'\\' || c == L'/' || c == L':' || c == L'"' ||
           c == L'<' || c == L'>' || c == L'|' || c == L'?' || c == L'*';
  });
}
inline bool Name(std::string_view encoded, std::wstring* result) {
  if (encoded.empty() || encoded.size() > 2040 || encoded.size() % 2 || !Hex(encoded)) return false;
  std::string utf8(encoded.size() / 2, '\0');
  const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
  for (size_t i = 0; i < utf8.size(); ++i)
    utf8[i] = static_cast<char>((digit(encoded[i * 2]) << 4) | digit(encoded[i * 2 + 1]));
  const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (count <= 0 || count > 255) return false;
  result->assign(static_cast<size_t>(count), L'\0');
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
      result->data(), count) == count && Leaf(*result);
}
inline bool Directory(std::wstring_view directory, std::string_view package) {
  const std::wstring prefix(package.begin(), package.end());
  if (!directory.starts_with(prefix + L"-") || directory.size() == prefix.size() + 1) return false;
  uint64_t suffix = 0;
  std::string digits;
  for (const wchar_t c : directory.substr(prefix.size() + 1)) {
    if (c < L'0' || c > L'9') return false;
    digits += static_cast<char>(c);
  }
  return Number(digits, &suffix);
}
inline std::vector<std::string_view> Fields(std::string_view value) {
  std::vector<std::string_view> fields;
  for (;;) {
    const auto separator = value.find('|');
    if (fields.size() == 5) return {};
    fields.push_back(value.substr(0, separator));
    if (separator == value.npos) return fields;
    value.remove_prefix(separator + 1);
  }
}
inline bool Parse(std::string_view content, Policy* result) {
  constexpr std::string_view header = "GESHER-PACKAGE-RESOURCES 1\n";
  if (!result || content.size() > kPolicyLimit || !content.starts_with(header) || !content.ends_with('\n') ||
      std::any_of(content.begin(), content.end(), [](unsigned char c) { return c != '\n' && (c < 32 || c > 126); })) return false;
  Policy parsed;
  content.remove_prefix(header.size());
  std::set<std::string_view> seen;
  while (!content.empty()) {
    const auto end = content.find('\n');
    if (end == content.npos) return false;
    const auto line = content.substr(0, end);
    content.remove_prefix(end + 1);
    const auto equals = line.find('=');
    if (equals == line.npos) return false;
    const auto key = line.substr(0, equals), value = line.substr(equals + 1);
    if (key != "archive" && !seen.insert(key).second) return false;
    if (key == "package") {
      if (!shared_storage_broker::ValidPackage(value) || value.size() > 255) return false;
      parsed.package = value;
    } else if (key == "uid") {
      if (!Number(value, &parsed.uid) || parsed.uid < 10000 || parsed.uid > 19999) return false;
    } else if (key == "owner" || key == "generation" || key == "authorization") {
      if (!Identifier(value)) return false;
      (key == "owner" ? parsed.owner : key == "generation" ? parsed.generation : parsed.authorization) = value;
    } else if (key == "directory") {
      if (!Name(value, &parsed.directory)) return false;
    } else if (key == "archive") {
      const auto fields = Fields(value);
      if (fields.size() != 5 || parsed.archives.size() >= kArchiveLimit) return false;
      std::wstring leaf; Archive archive;
      if (!Name(fields[0], &leaf) || !(leaf == L"base.apk" ||
          (leaf.starts_with(L"split_") && leaf.ends_with(L".apk") && leaf.size() > 10 && leaf.size() <= 131 &&
           ((leaf[6] >= L'A' && leaf[6] <= L'Z') || (leaf[6] >= L'a' && leaf[6] <= L'z') ||
            (leaf[6] >= L'0' && leaf[6] <= L'9') || leaf[6] == L'_') &&
           std::all_of(leaf.begin() + 6, leaf.end() - 4, [](wchar_t c) {
             return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') ||
                 (c >= L'0' && c <= L'9') || c == L'_' || c == L'.' || c == L'-';
           }))) ||
          !Number(fields[1], &archive.volume) || !Number(fields[2], &archive.file_id) ||
          !Number(fields[3], &archive.size) || archive.size > static_cast<uint64_t>(INT64_MAX) ||
          fields[4].size() != 64 || !Hex(fields[4])) return false;
      archive.digest = fields[4];
      for (const auto& [existing, ignored] : parsed.archives) {
        (void)ignored;
        if (_wcsicmp(existing.c_str(), leaf.c_str()) == 0) return false;
      }
      if (!parsed.archives.emplace(std::move(leaf), std::move(archive)).second) return false;
    } else return false;
  }
  if (seen.size() != 6 || parsed.owner.empty() || parsed.generation.empty() || parsed.authorization.empty() ||
      !Directory(parsed.directory, parsed.package) || !parsed.archives.count(L"base.apk")) return false;
  *result = std::move(parsed);
  return true;
}

struct Snapshot {
  FILE_ID_INFO id{};
  BY_HANDLE_FILE_INFORMATION info{};
};
inline bool Inspect(HANDLE file, Snapshot* snapshot) {
  return GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &snapshot->info) &&
      !(snapshot->info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
      snapshot->info.nNumberOfLinks == 1 &&
      GetFileInformationByHandleEx(file, FileIdInfo, &snapshot->id, sizeof(snapshot->id));
}
inline bool Same(const Snapshot& left, const Snapshot& right) {
  return left.id.VolumeSerialNumber == right.id.VolumeSerialNumber &&
      !std::memcmp(left.id.FileId.Identifier, right.id.FileId.Identifier, sizeof(left.id.FileId.Identifier)) &&
      left.info.nFileSizeHigh == right.info.nFileSizeHigh && left.info.nFileSizeLow == right.info.nFileSizeLow &&
      left.info.ftLastWriteTime.dwHighDateTime == right.info.ftLastWriteTime.dwHighDateTime &&
      left.info.ftLastWriteTime.dwLowDateTime == right.info.ftLastWriteTime.dwLowDateTime;
}
template<class Live> inline bool Digest(HANDLE file, std::string_view expected, const Live& live) {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
  struct CloseAlgorithm { BCRYPT_ALG_HANDLE value; ~CloseAlgorithm() { BCryptCloseAlgorithmProvider(value, 0); } } close_algorithm{algorithm};
  BCRYPT_HASH_HANDLE hash = nullptr;
  if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0) return false;
  struct CloseHash { BCRYPT_HASH_HANDLE value; ~CloseHash() { BCryptDestroyHash(value); } } close_hash{hash};
  std::array<BYTE, 65536> buffer{};
  for (;;) {
    if (!live()) return false;
    DWORD count = 0;
    if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)) return false;
    if (!count) break;
    if (BCryptHashData(hash, buffer.data(), count, 0) < 0) return false;
  }
  BYTE digest[32]{};
  if (BCryptFinishHash(hash, digest, sizeof(digest), 0) < 0) return false;
  constexpr char hex[] = "0123456789abcdef";
  std::string encoded;
  for (const BYTE byte : digest) { encoded += hex[byte >> 4]; encoded += hex[byte & 15]; }
  return encoded == expected && live();
}
inline int Open(const rooted::Roots& roots, std::wstring_view path, rooted::OpenRequest request, OwnedHandle* result) {
  HANDLE opened = INVALID_HANDLE_VALUE;
  const int error = rooted::Open(roots, rooted::Area::kCredential, path, request, &opened);
  if (!error) result->reset(opened);
  return error;
}
inline bool Bytes(HANDLE file, size_t limit, std::string* result) {
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || static_cast<uint64_t>(size.QuadPart) > limit) return false;
  result->assign(static_cast<size_t>(size.QuadPart), '\0');
  DWORD read = 0;
  return ReadFile(file, result->data(), static_cast<DWORD>(result->size()), &read, nullptr) && read == result->size();
}
inline bool ReadPolicy(const rooted::Roots& roots, std::string_view package, Policy* policy, Snapshot* snapshot) {
  if (!shared_storage_broker::ValidPackage(package) || package.size() > 255) return false;
  OwnedHandle file; rooted::OpenRequest read;
  if (Open(roots, L"system/package-resources/" + std::wstring(package.begin(), package.end()), read, &file) ||
      !Inspect(file.get(), snapshot) || snapshot->info.nNumberOfLinks != 1) return false;
  std::string content;
  if (!Bytes(file.get(), kPolicyLimit, &content) || !Parse(content, policy) || policy->package != package) return false;
  Snapshot after;
  return Inspect(file.get(), &after) && Same(*snapshot, after);
}
inline bool Owner(const rooted::Roots& roots, std::string_view package, std::string_view owner) {
  OwnedHandle file; rooted::OpenRequest read;
  Snapshot snapshot;
  if (Open(roots, L"system/package-enabled-owners/" + std::wstring(package.begin(), package.end()), read, &file) ||
      !Inspect(file.get(), &snapshot) || snapshot.info.nNumberOfLinks != 1) return false;
  std::string actual;
  return Bytes(file.get(), 36, &actual) && actual == owner;
}
inline bool Valid(const wire::Request& request) {
  const uint32_t allowed = wire::kAccessMask | wire::kOverlapped | wire::kWriteThrough | wire::kShareOverride | wire::kShareMask;
  const uint32_t access = request.flags & wire::kAccessMask;
  return request.magic == wire::kMagic && request.version == wire::kVersion && request.source_area == kArea &&
      request.operation == wire::Op::kOpen && request.target_area == wire::kCredential && !request.target_units &&
      request.path_units <= 4096 && (request.flags & ~allowed) == 0 &&
      (access == wire::kRead || access == wire::kMetadata) &&
      (!(request.flags & wire::kShareMask) || (request.flags & wire::kShareOverride)) &&
      (!(request.flags & wire::kShareOverride) || (request.flags & wire::kShareMask) == wire::kShareMask);
}
template<class Live> inline int Dispatch(const wchar_t* data, const Peer& guest, const wire::Request& request,
                    const std::wstring& path, const std::wstring& target, OwnedHandle* result, bool* created,
                    const Live& live, const char** phase = nullptr) {
  const auto mark = [phase](const char* value) { if (phase) *phase = value; };
  mark("admission");
  if (!result || !created) return EINVAL;
  result->reset();
  *created = false;
  if (!live() || !data || !*data || !Valid(request) || !target.empty() ||
      guest.role != binder_peer::Role::kApplication || !shared_storage_broker::ValidPackage(guest.package)) return EACCES;
  mark("archive-path");
  const auto slash = path.find(L'/');
  if (slash == path.npos || path.find(L'/', slash + 1) != path.npos) return EACCES;
  const auto directory = path.substr(0, slash), leaf = path.substr(slash + 1);
  const auto separator = directory.find(L'-');
  if (separator == directory.npos || !Leaf(directory) || !Leaf(leaf)) return EACCES;
  std::string source_package;
  for (const wchar_t c : directory.substr(0, separator)) {
    if (c > 127) return EACCES;
    source_package += static_cast<char>(c);
  }
  if (!shared_storage_broker::ValidPackage(source_package) || !Directory(directory, source_package)) return EACCES;
  mark("data-root");
  OwnedHandle root(CreateFileW(data, FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (!root || root.get() == INVALID_HANDLE_VALUE) return EACCES;
  BY_HANDLE_FILE_INFORMATION root_info{};
  if (!GetFileInformationByHandle(root.get(), &root_info) ||
      !(root_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      (root_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return EACCES;
  rooted::Roots roots{root.get(), INVALID_HANDLE_VALUE};
  Policy reader, source; Snapshot reader_snapshot, source_snapshot;
  mark("reader-policy");
  if (!ReadPolicy(roots, guest.package, &reader, &reader_snapshot)) return EACCES;
  mark("reader-identity");
  if (reader.uid != guest.uid || reader.owner != shared_storage_broker::InstallationString(guest.installation)) return EACCES;
  mark("source-policy");
  if (!ReadPolicy(roots, source_package, &source, &source_snapshot) || source.directory != directory) return EACCES;
  mark("reader-owner");
  if (!Owner(roots, reader.package, reader.owner)) return EACCES;
  mark("source-owner");
  if (!Owner(roots, source.package, source.owner)) return EACCES;
  // Android's installed APKs are public read-only code. Package visibility
  // limits discovery, not opening a known current publicSourceDir. Enrollment
  // and current installation indexes remain mandatory on both sides.
  mark("archive-index");
  const auto archive = source.archives.find(leaf);
  if (archive == source.archives.end()) return EACCES;
  const std::wstring relative = L"app/" + directory + L"/" + leaf;
  // This short-lived independent pin verifies the actual immutable bytes.
  // It is never exported; every handle, including the returned one, shares DELETE.
  OwnedHandle pin; rooted::OpenRequest metadata;
  metadata.access = (request.flags & wire::kAccessMask) == wire::kMetadata ? rooted::Access::kMetadata : rooted::Access::kRead;
  metadata.share_mode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  Snapshot pinned, opened;
  mark("archive-open-identity");
  if (Open(roots, relative, metadata, &pin) || !Inspect(pin.get(), &pinned) ||
      pinned.info.dwVolumeSerialNumber != archive->second.volume ||
      ((uint64_t{pinned.info.nFileIndexHigh} << 32) | pinned.info.nFileIndexLow) != archive->second.file_id ||
      ((uint64_t{pinned.info.nFileSizeHigh} << 32) | pinned.info.nFileSizeLow) != archive->second.size) return EACCES;
  mark("archive-digest");
  if ((request.flags & wire::kAccessMask) == wire::kRead && !Digest(pin.get(), archive->second.digest, live)) return EACCES;
  rooted::OpenRequest read;
  read.access = (request.flags & wire::kAccessMask) == wire::kMetadata ? rooted::Access::kMetadata : rooted::Access::kRead;
  read.overlapped = (request.flags & wire::kOverlapped) != 0;
  read.write_through = (request.flags & wire::kWriteThrough) != 0;
  read.share_mode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  OwnedHandle offered;
  mark("offered-archive");
  const int error = Open(roots, relative, read, &offered);
  if (error) return error;
  if (!Inspect(offered.get(), &opened) || !Same(pinned, opened)) return EACCES;
  Policy current_reader, current_source; Snapshot reader_after, source_after;
  mark("publication-recheck");
  if (!ReadPolicy(roots, reader.package, &current_reader, &reader_after) || !Same(reader_snapshot, reader_after) ||
      !ReadPolicy(roots, source.package, &current_source, &source_after) || !Same(source_snapshot, source_after) ||
      current_reader.owner != reader.owner || current_reader.generation != reader.generation ||
      current_reader.authorization != reader.authorization || current_source.owner != source.owner ||
      current_source.generation != source.generation || current_source.authorization != source.authorization ||
      !Owner(roots, reader.package, reader.owner) || !Owner(roots, source.package, source.owner) || !live()) return EACCES;
  *result = std::move(offered);
  mark("complete");
  return 0;
}
} // namespace gesher::package_resources_broker
