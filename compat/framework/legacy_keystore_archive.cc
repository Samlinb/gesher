// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "legacy_keystore_archive.h"

#include <windows.h>
#include <winternl.h>
#include <bcrypt.h>
#include <sddl.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <set>
#include <string_view>
#include <vector>
#include <utility>

namespace gesher::keystore {
namespace {

constexpr size_t kMaximum = 16 * 1024 * 1024;
constexpr wchar_t kStore[] = L".gesher-keystore";
constexpr wchar_t kLock[] = L".gesher-keystore.lock";
constexpr DWORD kSharing = FILE_SHARE_READ | FILE_SHARE_DELETE;
struct Failure { DWORD code; };
void Require(bool ok, DWORD error = ERROR_INVALID_DATA) {
  if (!ok) throw Failure{error};
}
void Win(bool ok) { if (!ok) throw Failure{GetLastError()}; }
struct Handle {
  HANDLE value = INVALID_HANDLE_VALUE;
  Handle() = default;
  explicit Handle(HANDLE h) : value(h) {}
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  Handle(Handle&& other) noexcept : value(other.value) { other.value = INVALID_HANDLE_VALUE; }
  Handle& operator=(Handle&& other) noexcept {
    if (this != &other) {
      if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
      value = other.value; other.value = INVALID_HANDLE_VALUE;
    }
    return *this;
  }
  ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct Local {
  void* value = nullptr;
  ~Local() { if (value) LocalFree(value); }
};
DWORD NativeError(NTSTATUS status) {
  using Convert = ULONG(WINAPI*)(NTSTATUS);
  const auto convert = reinterpret_cast<Convert>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError")));
  return convert ? convert(status) : ERROR_GEN_FAILURE;
}
std::wstring FullPath(const std::u16string& input) {
  Require(!input.empty() && input.size() < 32700 && input.find(u'\0') == input.npos,
          ERROR_INVALID_NAME);
  std::wstring path(input.begin(), input.end());
  if (path.starts_with(L"/mnt/") && path.size() >= 6 &&
      ((path[5] >= L'a' && path[5] <= L'z') || (path[5] >= L'A' && path[5] <= L'Z')) &&
      (path.size() == 6 || path[6] == L'/')) {
    path = std::wstring(1, path[5]) + L":" + (path.size() == 6 ? L"\\" : path.substr(6));
  }
  std::replace(path.begin(), path.end(), L'/', L'\\');
  const DWORD size = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
  Require(size > 0 && size < 32760, ERROR_INVALID_NAME);
  std::wstring result(size, L'\0');
  const DWORD used = GetFullPathNameW(path.c_str(), size, result.data(), nullptr);
  Require(used > 0 && used < size, ERROR_INVALID_NAME);
  result.resize(used);
  while (result.size() > 3 && result.back() == L'\\') result.pop_back();
  return result;
}
HANDLE OpenRelative(HANDLE parent, std::wstring_view name, DWORD access, DWORD sharing,
                    ULONG disposition, bool directory, void* descriptor = nullptr,
                    bool* created = nullptr) {
  using Create = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
      PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
  const auto create = reinterpret_cast<Create>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile")));
  Require(create != nullptr, ERROR_NOT_SUPPORTED);
  const auto bytes = static_cast<USHORT>(name.size() * sizeof(wchar_t));
  UNICODE_STRING text{bytes, bytes, const_cast<wchar_t*>(name.data())};
  OBJECT_ATTRIBUTES attributes{};
  InitializeObjectAttributes(&attributes, &text, OBJ_CASE_INSENSITIVE, parent, descriptor);
  IO_STATUS_BLOCK io{};
  HANDLE result = INVALID_HANDLE_VALUE;
  const ULONG options = FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT |
      (directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE);
  const NTSTATUS status = create(&result, access | SYNCHRONIZE, &attributes, &io, nullptr,
      FILE_ATTRIBUTE_NORMAL, sharing, disposition, options, nullptr, 0);
  if (status < 0) throw Failure{NativeError(status)};
  if (created) *created = io.Information == FILE_CREATED;
  return result;
}
BY_HANDLE_FILE_INFORMATION Info(HANDLE file, bool directory) {
  Require(GetFileType(file) == FILE_TYPE_DISK, ERROR_INVALID_HANDLE);
  BY_HANDLE_FILE_INFORMATION info{};
  Win(GetFileInformationByHandle(file, &info));
  Require(!(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT), ERROR_CANT_ACCESS_FILE);
  Require(bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == directory, ERROR_DIRECTORY);
  if (!directory) Require(info.nNumberOfLinks == 1, ERROR_TOO_MANY_LINKS);
  return info;
}
FILE_ID_INFO Identity(HANDLE file) {
  FILE_ID_INFO id{};
  if (GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof(id))) return id;
  const DWORD error = GetLastError();
  Require(error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_PARAMETER ||
      error == ERROR_INVALID_FUNCTION, error);
  const auto info = Info(file, false);
  id.VolumeSerialNumber = info.dwVolumeSerialNumber;
  const uint64_t index = (uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
  std::memcpy(id.FileId.Identifier, &index, sizeof(index));
  return id;
}
bool Same(HANDLE first, HANDLE second) {
  const auto a = Identity(first), b = Identity(second);
  return a.VolumeSerialNumber == b.VolumeSerialNumber &&
      std::memcmp(a.FileId.Identifier, b.FileId.Identifier, sizeof(a.FileId.Identifier)) == 0;
}
std::vector<BYTE> Read(HANDLE file) {
  const auto info = Info(file, false);
  const uint64_t length = (uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
  Require(length <= kMaximum, ERROR_FILE_TOO_LARGE);
  LARGE_INTEGER zero{};
  Win(SetFilePointerEx(file, zero, nullptr, FILE_BEGIN));
  std::vector<BYTE> result(static_cast<size_t>(length));
  size_t offset = 0;
  while (offset < result.size()) {
    DWORD got = 0;
    Win(ReadFile(file, result.data() + offset, static_cast<DWORD>(result.size() - offset), &got, nullptr));
    Require(got != 0, ERROR_HANDLE_EOF);
    offset += got;
  }
  return result;
}
void Write(HANDLE file, const std::vector<BYTE>& data) {
  size_t offset = 0;
  while (offset < data.size()) {
    DWORD written = 0;
    Win(WriteFile(file, data.data() + offset, static_cast<DWORD>(data.size() - offset), &written, nullptr));
    Require(written != 0, ERROR_WRITE_FAULT);
    offset += written;
  }
  Win(FlushFileBuffers(file));
}
std::wstring Hex(const BYTE* data, size_t size) {
  constexpr wchar_t digits[] = L"0123456789abcdef";
  std::wstring value;
  value.reserve(size * 2);
  for (size_t i = 0; i < size; ++i) {
    value += digits[data[i] >> 4];
    value += digits[data[i] & 15];
  }
  return value;
}
std::wstring Hash(const std::vector<BYTE>& data) {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  Require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0,
          ERROR_GEN_FAILURE);
  struct Algorithm { BCRYPT_ALG_HANDLE value; ~Algorithm() { BCryptCloseAlgorithmProvider(value, 0); } } a{algorithm};
  BCRYPT_HASH_HANDLE hash = nullptr;
  Require(BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0, ERROR_GEN_FAILURE);
  struct Digest { BCRYPT_HASH_HANDLE value; ~Digest() { BCryptDestroyHash(value); } } d{hash};
  Require(BCryptHashData(hash, const_cast<BYTE*>(data.data()), static_cast<ULONG>(data.size()), 0) >= 0,
          ERROR_GEN_FAILURE);
  std::array<BYTE, 32> digest{};
  Require(BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0, ERROR_GEN_FAILURE);
  return Hex(digest.data(), digest.size());
}
std::vector<BYTE> Security(HANDLE file, SECURITY_INFORMATION flags) {
  DWORD size = 0;
  GetKernelObjectSecurity(file, flags, nullptr, 0, &size);
  Require(GetLastError() == ERROR_INSUFFICIENT_BUFFER && size > 0 && size <= 65536,
          ERROR_INVALID_SECURITY_DESCR);
  std::vector<BYTE> result(size);
  Win(GetKernelObjectSecurity(file, flags, result.data(), size, &size));
  return result;
}
std::wstring SidString(PSID sid) {
  Local text;
  Win(ConvertSidToStringSidW(sid, reinterpret_cast<LPWSTR*>(&text.value)));
  return static_cast<const wchar_t*>(text.value);
}
std::vector<BYTE> TokenInfo(HANDLE token, TOKEN_INFORMATION_CLASS type) {
  DWORD size = 0;
  GetTokenInformation(token, type, nullptr, 0, &size);
  Require(GetLastError() == ERROR_INSUFFICIENT_BUFFER && size > 0 && size <= 65536);
  std::vector<BYTE> result(size);
  Win(GetTokenInformation(token, type, result.data(), size, &size));
  return result;
}
struct ArchiveSecurity {
  Local descriptor;
  std::vector<BYTE> user, container;
  ArchiveSecurity() {
    Handle token;
    Win(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value));
    user = TokenInfo(token.value, TokenUser);
    const PSID owner = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
    std::wstring trustees = L"(A;OICI;FA;;;SY)";
    // NTFS coalesces identical SYSTEM/user ACEs when the broker itself runs
    // as SYSTEM. Build that same policy once, so exact verification also
    // succeeds under the service identity without accepting extra trustees.
    if (!IsWellKnownSid(owner, WinLocalSystemSid))
      trustees += L"(A;OICI;FA;;;" + SidString(owner) + L")";
    DWORD contained = 0, size = 0;
    Win(GetTokenInformation(token.value, TokenIsAppContainer, &contained, sizeof(contained), &size));
    if (contained) {
      container = TokenInfo(token.value, TokenAppContainerSid);
      const PSID sid = reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION*>(container.data())->TokenAppContainer;
      Require(IsValidSid(sid) != FALSE, ERROR_INVALID_SID);
      trustees += L"(A;OICI;FA;;;" + SidString(sid) + L")";
    }
    // OWNER RIGHTS suppresses implicit owner WRITE_DAC, including siblings
    // whose normal TokenUser is the same private service/desktop account.
    const std::wstring sddl = L"O:" + SidString(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid) + L"D:P" + trustees + L"(A;OICI;RC;;;OW)S:(ML;OICI;NW;;;LW)";
    Win(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
        reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value), nullptr));
  }
  void Verify(HANDLE file, const char** phase = nullptr) const {
    if (phase) *phase = "legacy-archive.security-query";
    const auto actual = Security(file, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION);
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision = 0;
    Win(GetSecurityDescriptorControl(const_cast<BYTE*>(actual.data()), &control, &revision));
    if (phase) *phase = "legacy-archive.security-protected";
    Require((control & SE_DACL_PROTECTED) != 0, ERROR_ACCESS_DENIED);
    PSID owner = nullptr;
    BOOL defaulted = FALSE;
    Win(GetSecurityDescriptorOwner(const_cast<BYTE*>(actual.data()), &owner, &defaulted));
    const PSID expected_owner = reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid;
    if (phase) *phase = "legacy-archive.security-owner";
    Require(owner && EqualSid(owner, expected_owner), ERROR_ACCESS_DENIED);
    PACL wanted = nullptr, found = nullptr;
    BOOL present = FALSE;
    Win(GetSecurityDescriptorDacl(descriptor.value, &present, &wanted, &defaulted));
    Require(present && wanted, ERROR_INVALID_ACL);
    Win(GetSecurityDescriptorDacl(const_cast<BYTE*>(actual.data()), &present, &found, &defaulted));
    if (phase) *phase = "legacy-archive.security-ace-count";
    Require(present && found && IsValidAcl(found) && found->AceCount == wanted->AceCount, ERROR_ACCESS_DENIED);
    for (DWORD i = 0; i < found->AceCount; ++i) {
      void* a = nullptr;
      void* b = nullptr;
      Win(GetAce(found, i, &a));
      Win(GetAce(wanted, i, &b));
      const auto* first = static_cast<const ACE_HEADER*>(a);
      const auto* second = static_cast<const ACE_HEADER*>(b);
      if (phase) *phase = "legacy-archive.security-ace-bytes";
      Require(first->AceSize == second->AceSize && std::memcmp(a, b, first->AceSize) == 0, ERROR_ACCESS_DENIED);
    }
  }
};
struct Cursor {
  const std::vector<BYTE>& input;
  size_t position = 0;
  size_t Take(size_t count) {
    Require(count <= input.size() - position);
    const size_t at = position;
    position += count;
    return at;
  }
  uint32_t U32() {
    const size_t at = Take(4);
    return uint32_t(input[at]) << 24 | uint32_t(input[at + 1]) << 16 |
        uint32_t(input[at + 2]) << 8 | input[at + 3];
  }
  void Utf() {
    const size_t at = Take(2);
    Take(size_t(input[at]) << 8 | input[at + 1]);
  }
  void Blob() { Take(U32()); }
};
void U32(std::vector<BYTE>* output, uint32_t value) {
  for (int shift : {24, 16, 8, 0}) output->push_back(static_cast<BYTE>(value >> shift));
}
std::vector<BYTE> ScrubDraft(const std::vector<BYTE>& input, bool* changed) {
  Cursor cursor{input};
  const uint32_t magic = cursor.U32();
  Require(magic == 0x474b5331 || magic == 0x474b5332 || magic == 0x474b4131);
  const uint32_t count = cursor.U32();
  Require(count <= input.size() / 21);
  *changed = magic != 0x474b4131;
  std::vector<BYTE> output;
  output.reserve(input.size());
  U32(&output, 0x474b4131);
  U32(&output, count);
  std::set<std::string> aliases;
  auto copy = [&](size_t first, size_t last) {
    output.insert(output.end(), input.begin() + first, input.begin() + last);
  };
  for (uint32_t i = 0; i < count; ++i) {
    const size_t start = cursor.position;
    cursor.Utf();
    Require(aliases.emplace(reinterpret_cast<const char*>(input.data() + start), cursor.position - start).second);
    const BYTE kind = input[cursor.Take(1)];
    Require(kind >= 1 && kind <= 3);
    cursor.Take(8);
    cursor.Utf();
    const size_t metadata_end = cursor.position;
    const BYTE flag = magic == 0x474b5331 ? BYTE(kind == 3 ? 0 : 1) : input[cursor.Take(1)];
    Require(flag <= 2 && (kind != 3 || flag == 0));
    const size_t key_start = cursor.position;
    const uint32_t key_size = cursor.U32();
    cursor.Take(key_size);
    Require(kind != 3 || key_size == 0);
    const size_t chain_start = cursor.position;
    const uint32_t certificates = cursor.U32();
    Require(certificates <= (input.size() - cursor.position) / 4);
    for (uint32_t c = 0; c < certificates; ++c) cursor.Blob();
    copy(start, metadata_end);
    const bool legacy = kind != 3 && flag == 1;
    output.push_back(legacy ? 2 : flag);
    if (legacy) {
      U32(&output, 0);
      *changed = true;
    } else {
      Require(flag != 2 || key_size == 0);
      copy(key_start, chain_start);
    }
    copy(chain_start, cursor.position);
    Require(output.size() <= kMaximum, ERROR_FILE_TOO_LARGE);
  }
  Require(cursor.position == input.size());
  return output;
}
// Main's GKS2..GKS5 store their authorization AFTER the key and certificates.
// Draft PR GKS2 used a flag BEFORE the key. Never guess when both schemas parse.
struct ModernEntry {
  std::vector<BYTE> metadata, key, chain, authorization;
  bool archived = false;
};
struct ModernStore {
  std::vector<ModernEntry> entries;
  bool changed = false;
};
BYTE Boolean(Cursor& cursor) {
  const BYTE value = cursor.input[cursor.Take(1)];
  Require(value <= 1);
  return value;
}
std::vector<BYTE> Part(const Cursor& cursor, size_t first) {
  return {cursor.input.begin() + first, cursor.input.begin() + cursor.position};
}
void Names(Cursor& cursor) {
  const uint32_t count = cursor.U32();
  Require(count <= 1024);
  for (uint32_t n = 0; n < count; ++n) cursor.Utf();
}
ModernStore ParseModern(const std::vector<BYTE>& input) {
  Cursor cursor{input};
  const uint32_t magic = cursor.U32();
  Require(magic >= 0x474b5332 && magic <= 0x474b5336);
  const bool current = magic >= 0x474b5334;
  if (magic >= 0x474b5333) cursor.Take(16);  // Persisted revision UUID.
  const uint32_t count = cursor.U32();
  Require(count <= input.size() / 21);
  ModernStore store;
  std::set<std::string> aliases;
  for (uint32_t n = 0; n < count; ++n) {
    ModernEntry entry;
    size_t first = cursor.position;
    cursor.Utf();
    Require(aliases.emplace(reinterpret_cast<const char*>(input.data() + first), cursor.position - first).second);
    const BYTE kind = input[cursor.Take(1)];
    Require(kind >= 1 && kind <= 3);
    cursor.Take(8);
    cursor.Utf();
    entry.metadata = Part(cursor, first);
    if (magic == 0x474b5336) entry.archived = Boolean(cursor) != 0;
    first = cursor.position;
    const uint32_t key_size = cursor.U32();
    cursor.Take(key_size);
    entry.key = Part(cursor, first);
    Require(kind != 3 || (key_size == 0 && !entry.archived));
    Require(!entry.archived || key_size == 0);
    first = cursor.position;
    const uint32_t certificates = cursor.U32();
    Require(certificates <= (input.size() - cursor.position) / 4);
    Require(kind != 3 || certificates == 1);
    Require(kind != 2 || certificates != 0);
    for (uint32_t c = 0; c < certificates; ++c) cursor.Blob();
    entry.chain = Part(cursor, first);
    const bool authorization = Boolean(cursor) != 0;
    Require(!authorization || (kind != 3 && (current || kind == 1) && !entry.archived));
    entry.authorization.push_back(authorization ? 1 : 0);
    if (authorization) {
      first = cursor.position;
      cursor.Take(16 + 12);  // Key UUID, size, origin and purposes.
      Names(cursor); Names(cursor);  // Block modes and encryption paddings.
      auto part = Part(cursor, first);
      entry.authorization.insert(entry.authorization.end(), part.begin(), part.end());
      if (current) {
        first = cursor.position; Names(cursor); part = Part(cursor, first);
        entry.authorization.insert(entry.authorization.end(), part.begin(), part.end());
      } else U32(&entry.authorization, 0);  // No asymmetric padding field yet.
      first = cursor.position; Names(cursor); part = Part(cursor, first);
      entry.authorization.insert(entry.authorization.end(), part.begin(), part.end());
      if (current) {
        first = cursor.position; Names(cursor); part = Part(cursor, first);
        entry.authorization.insert(entry.authorization.end(), part.begin(), part.end());
      } else U32(&entry.authorization, 0);  // No MGF1 digest field yet.
      first = cursor.position;
      Boolean(cursor);
      for (int date = 0; date < 3; ++date) if (Boolean(cursor)) cursor.Take(8);
      part = Part(cursor, first);
      entry.authorization.insert(entry.authorization.end(), part.begin(), part.end());
      uint32_t uses = 0xffffffff;
      if (magic >= 0x474b5335) {
        uses = cursor.U32();
        Require(uses == 0xffffffff || (uses > 0 && uses <= 0x7fffffff));
      }
      U32(&entry.authorization, uses);
    } else if (kind != 3 && !entry.archived) {
      // The old raw bytes cannot establish the key's allowed uses. Keep the
      // original in the protected archive, expose only its alias/certificates.
      entry.archived = true;
      entry.key.assign(4, 0);
      store.changed = true;
    }
    store.entries.push_back(std::move(entry));
  }
  Require(cursor.position == input.size());
  return store;
}
std::vector<BYTE> Scrub(const std::vector<BYTE>& input, bool* changed) {
  Cursor header{input};
  const uint32_t magic = header.U32();
  if (magic == 0x474b5031) {  // GKP1 is an opaque app-identity DPAPI envelope.
    Require(input.size() > 4);
    *changed = false;
    return input;
  }
  if (magic == 0x474b5331 || magic == 0x474b4131) return ScrubDraft(input, changed);
  bool draft_valid = false, draft_changed = false, modern_valid = false;
  std::vector<BYTE> draft;
  if (magic == 0x474b5332) {
    try { draft = ScrubDraft(input, &draft_changed); draft_valid = true; }
    catch (const Failure& failure) { if (failure.code != ERROR_INVALID_DATA) throw; }
  }
  ModernStore modern;
  try { modern = ParseModern(input); modern_valid = true; }
  catch (const Failure& failure) { if (failure.code != ERROR_INVALID_DATA) throw; }
  // An empty GKS2 is byte-identical in both schemas and contains no key or
  // authorization whose interpretation could differ. Canonicalize that one
  // harmless case; reject every nonempty ambiguity.
  if (draft_valid && modern_valid && modern.entries.empty()) {
    *changed = draft_changed;
    return draft;
  }
  Require(draft_valid != modern_valid);  // Unknown or ambiguous format: retain bytes.
  if (draft_valid) { *changed = draft_changed; return draft; }
  *changed = modern.changed;
  if (!*changed) return input;
  std::vector<BYTE> output;
  U32(&output, 0x474b5336);  // GKS6: GKS5 plus an archived-key marker.
  std::array<BYTE, 16> revision{};
  Require(BCryptGenRandom(nullptr, revision.data(), static_cast<ULONG>(revision.size()),
      BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0, ERROR_GEN_FAILURE);
  output.insert(output.end(), revision.begin(), revision.end());
  U32(&output, static_cast<uint32_t>(modern.entries.size()));
  for (const auto& entry : modern.entries) {
    output.insert(output.end(), entry.metadata.begin(), entry.metadata.end());
    output.push_back(entry.archived ? 1 : 0);
    for (const auto* part : {&entry.key, &entry.chain, &entry.authorization})
      output.insert(output.end(), part->begin(), part->end());
    Require(output.size() <= kMaximum, ERROR_FILE_TOO_LARGE);
  }
  return output;
}

void Rename(HANDLE file, HANDLE directory, const std::wstring& name, bool replace) {
  using Set = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
  const auto set = reinterpret_cast<Set>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile")));
  Require(set != nullptr, ERROR_NOT_SUPPORTED);
  struct Header { ULONG flags; HANDLE root; ULONG bytes; WCHAR name[1]; };
  const size_t size = offsetof(Header, name) + name.size() * sizeof(wchar_t);
  std::vector<BYTE> memory(size);
  auto* info = reinterpret_cast<Header*>(memory.data());
  info->flags = replace ? 3 : 0;  // REPLACE_IF_EXISTS | POSIX_SEMANTICS.
  info->root = directory;
  info->bytes = static_cast<ULONG>(name.size() * sizeof(wchar_t));
  std::memcpy(info->name, name.data(), info->bytes);
  IO_STATUS_BLOCK io{};
  const NTSTATUS status = set(file, &io, info, static_cast<ULONG>(size), static_cast<FILE_INFORMATION_CLASS>(65));
  if (status < 0) throw Failure{NativeError(status)};
}
struct Temporary {
  Handle file;
  bool committed = false;
  Temporary(HANDLE directory, void* descriptor) {
    std::array<BYTE, 16> random{};
    Require(BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0, ERROR_GEN_FAILURE);
    file.value = OpenRelative(directory, L".gesher-key-" + Hex(random.data(), random.size()) + L".tmp",
        GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL, kSharing, FILE_CREATE, false, descriptor);
    Info(file.value, false);
  }
  ~Temporary() {
    if (!committed && file.value != INVALID_HANDLE_VALUE) {
      FILE_DISPOSITION_INFO erase{TRUE};
      SetFileInformationByHandle(file.value, FileDispositionInfo, &erase, sizeof(erase));
    }
  }
};
// Keep every ancestor pinned until the operation finishes; no component may
// redirect migration through a junction/symlink, including the trusted system
// parent of an archive whose final directory does not exist yet.
struct PinnedDirectory {
  std::vector<Handle> chain;
  explicit PinnedDirectory(const std::wstring& path, bool enumerate = false) {
    size_t first;
    if (path.size() >= 3 && path[1] == L':' && path[2] == L'\\') first = 3;
    else if (path.starts_with(L"\\\\")) {
      const size_t server = path.find(L'\\', 2);
      Require(server != path.npos, ERROR_INVALID_NAME);
      const size_t share = path.find(L'\\', server + 1);
      first = share == path.npos ? path.size() : share + 1;
    } else throw Failure{ERROR_INVALID_NAME};
    HANDLE root = CreateFileW(path.substr(0, first).c_str(),
        FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE |
            ((enumerate && first == path.size()) ? FILE_LIST_DIRECTORY : 0),
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    Win(root != INVALID_HANDLE_VALUE);
    chain.emplace_back(root);
    Info(root, true);
    while (first < path.size()) {
      const size_t slash = path.find(L'\\', first);
      const size_t end = slash == path.npos ? path.size() : slash;
      Require(end > first, ERROR_INVALID_NAME);
      Handle child(OpenRelative(chain.back().value,
          std::wstring_view(path).substr(first, end - first),
          FILE_READ_ATTRIBUTES | FILE_TRAVERSE |
              ((enumerate && end == path.size()) ? FILE_LIST_DIRECTORY : 0), FILE_SHARE_READ | FILE_SHARE_WRITE,
          FILE_OPEN, true));
      Info(child.value, true);
      chain.push_back(std::move(child));
      first = end + 1;
    }
  }
  HANDLE get() const { return chain.back().value; }
};

// Enumerate only documented store/recovery leaves. The source directory is
// already pinned no-follow; no child path or reparse target is traversed.
std::vector<std::wstring> RecoveryLeaves(HANDLE source) {
  std::vector<std::wstring> result;
  alignas(FILE_ID_BOTH_DIR_INFO) std::array<BYTE, 16384> buffer{};
  bool restart = true;
  size_t scanned = 0;
  for (;;) {
    const auto kind = restart ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo;
    if (!GetFileInformationByHandleEx(source, kind, buffer.data(), static_cast<DWORD>(buffer.size()))) {
      if (GetLastError() == ERROR_NO_MORE_FILES) break;
      throw Failure{GetLastError()};
    }
    restart = false;
    size_t offset = 0;
    for (;;) {
      Require(offset <= buffer.size() - offsetof(FILE_ID_BOTH_DIR_INFO, FileName));
      const auto* entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(buffer.data() + offset);
      Require(entry->FileNameLength % sizeof(wchar_t) == 0 &&
          entry->FileNameLength <= buffer.size() - offset - offsetof(FILE_ID_BOTH_DIR_INFO, FileName));
      Require(++scanned <= 65536, ERROR_BUFFER_OVERFLOW);
      std::wstring name(entry->FileName, entry->FileNameLength / sizeof(wchar_t));
      std::wstring lower = name;
      std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) {
        return c >= L'A' && c <= L'Z' ? wchar_t(c + (L'a' - L'A')) : c;
      });
      constexpr std::wstring_view native_prefix = L".gesher-key-";
      const bool native_temporary = lower.size() == native_prefix.size() + 32 + 4 &&
          lower.starts_with(native_prefix) && lower.ends_with(L".tmp") &&
          std::all_of(lower.begin() + native_prefix.size(), lower.end() - 4, [](wchar_t c) {
            return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f');
          });
      const bool sensitive = native_temporary || lower == L".gesher-keystore.tmp" ||
          (lower.starts_with(L".gesher-keystore-") && lower.ends_with(L".tmp")) ||
          lower.starts_with(L".gesher-keystore.preserved-") ||
          lower.starts_with(L".gesher-keystore.unreadable-") ||
          lower.starts_with(L".gesher-keystore.abandoned-");
      if (sensitive) {
        Require(!(entry->FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)),
            ERROR_CANT_ACCESS_FILE);
        Require(result.size() < 256, ERROR_BUFFER_OVERFLOW);
        result.push_back(std::move(name));
      }
      if (!entry->NextEntryOffset) break;
      Require(entry->NextEntryOffset >= offsetof(FILE_ID_BOTH_DIR_INFO, FileName) &&
          entry->NextEntryOffset <= buffer.size() - offset, ERROR_INVALID_DATA);
      offset += entry->NextEntryOffset;
    }
  }
  std::sort(result.begin(), result.end());
  return result;
}
bool Sealed(const std::vector<BYTE>& raw) {
  return raw.size() > 4 && raw[0] == 0x47 && raw[1] == 0x4b && raw[2] == 0x50 && raw[3] == 0x31;
}

void CommitArchive(HANDLE directory, const std::wstring& name, const std::vector<BYTE>& original,
                   const ArchiveSecurity& policy, const char** phase) {
  if (phase) *phase = "legacy-archive.temporary-create";
  Temporary pending(directory, policy.descriptor.value);
  policy.Verify(pending.file.value, phase);
  if (phase) *phase = "legacy-archive.temporary-write";
  Write(pending.file.value, original);
  Require(Read(pending.file.value) == original, ERROR_CRC);
  try {
    if (phase) *phase = "legacy-archive.commit-rename";
    Rename(pending.file.value, directory, name, false);
    pending.committed = true;
  } catch (const Failure& failure) {
    if (failure.code != ERROR_ALREADY_EXISTS && failure.code != ERROR_FILE_EXISTS) throw;
    Handle existing(OpenRelative(directory, name, GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ, FILE_OPEN, false));
    Info(existing.value, false);
    policy.Verify(existing.value, phase);
    Require(Read(existing.value) == original, ERROR_CRC);
  }
}
}  // namespace

uint32_t ArchiveLegacy(const std::u16string& data_directory, const std::u16string& archive_root,
                       const std::u16string& binding, const char** failure_phase) try {
  const auto phase = [failure_phase](const char* value) { if (failure_phase) *failure_phase = value; };
  phase("legacy-archive.paths");
  Require(binding.size() == 64 && std::all_of(binding.begin(), binding.end(), [](char16_t c) {
    return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f');
  }), ERROR_INVALID_NAME);
  const auto source_path = FullPath(data_directory), archive_path = FullPath(archive_root);
  Require(archive_path.size() > 3 && !archive_path.ends_with(L"\\"), ERROR_INVALID_NAME);
  const size_t split = archive_path.rfind(L'\\');
  Require(split != archive_path.npos && split + 1 < archive_path.size(), ERROR_INVALID_NAME);
  std::unique_ptr<PinnedDirectory> source_chain;
  phase("legacy-archive.source-pin");
  try { source_chain = std::make_unique<PinnedDirectory>(source_path, true); }
  catch (const Failure& failure) {
    if (failure.code == ERROR_PATH_NOT_FOUND || failure.code == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    throw;
  }
  const HANDLE source = source_chain->get();
  // A current/absent active store does not excuse old plaintext recovery
  // artifacts. Enumerate before the no-write fast path and again under lock.
  phase("legacy-archive.source-enumeration");
  const auto initial_recovery = RecoveryLeaves(source);
  bool active_changed = false;
  try {
    phase("legacy-archive.source-probe");
    Handle probe(OpenRelative(source, kStore, GENERIC_READ, kSharing, FILE_OPEN, false));
    Scrub(Read(probe.value), &active_changed);
  } catch (const Failure& failure) {
    if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw;
  }
  if (!active_changed && initial_recovery.empty()) return ERROR_SUCCESS;
  Handle lock;
  const ULONGLONG deadline = GetTickCount64() + 5000;
  for (;;) {
    try {
      phase("legacy-archive.provider-lock");
      lock.value = OpenRelative(source, kLock, GENERIC_WRITE | FILE_READ_ATTRIBUTES,
          0, FILE_OPEN_IF, false);
      break;
    } catch (const Failure& failure) {
      if (failure.code != ERROR_SHARING_VIOLATION && failure.code != ERROR_LOCK_VIOLATION) throw;
      if (GetTickCount64() >= deadline) return ERROR_TIMEOUT;
      Sleep(10);
    }
  }
  Info(lock.value, false);
  const auto recovery = RecoveryLeaves(source);
  std::unique_ptr<ArchiveSecurity> policy;
  std::unique_ptr<PinnedDirectory> archive_parent;
  Handle archive, bucket;
  auto archive_bytes = [&](const std::vector<BYTE>& raw) {
    if (!policy) {
      phase("legacy-archive.security-build");
      policy = std::make_unique<ArchiveSecurity>();
      phase("legacy-archive.parent-pin");
      archive_parent = std::make_unique<PinnedDirectory>(archive_path.substr(0, split == 2 ? 3 : split));
      phase("legacy-archive.directory-create");
      archive.value = OpenRelative(archive_parent->get(), archive_path.substr(split + 1),
          FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL,
          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN_IF, true, policy->descriptor.value);
      Info(archive.value, true); policy->Verify(archive.value, failure_phase);
      const std::wstring name(binding.begin(), binding.end());
      phase("legacy-archive.bucket-create");
      bucket.value = OpenRelative(archive.value, name,
          FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_READ_ATTRIBUTES | READ_CONTROL,
          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN_IF, true, policy->descriptor.value);
      Info(bucket.value, true); policy->Verify(bucket.value, failure_phase);
    }
    CommitArchive(bucket.value, Hash(raw) + L".gks", raw, *policy, failure_phase);
  };
  size_t total_bytes = 0;
  auto read_bounded = [&](HANDLE file) {
    auto raw = Read(file);
    Require(raw.size() <= 64 * 1024 * 1024 - total_bytes, ERROR_FILE_TOO_LARGE);
    total_bytes += raw.size();
    return raw;
  };
  auto recheck = [&](HANDLE original, const std::wstring& name, const std::vector<BYTE>& raw) {
    Handle current(OpenRelative(source, name, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN, false));
    Info(current.value, false);
    Require(Same(original, current.value) && Read(original) == raw, ERROR_RETRY);
  };
  auto replace = [&](HANDLE original, const std::wstring& original_name,
                     const std::vector<BYTE>& raw, const std::vector<BYTE>& clean, bool recovery_only) {
    phase("legacy-archive.source-security");
    auto descriptor = Security(original, DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION);
    Win(SetSecurityDescriptorControl(descriptor.data(), SE_DACL_PROTECTED, SE_DACL_PROTECTED));
    phase("legacy-archive.source-temporary");
    Temporary replacement(source, descriptor.data());
    phase("legacy-archive.source-write");
    Write(replacement.file.value, clean);
    Require(Read(replacement.file.value) == clean, ERROR_CRC);
    recheck(original, original_name, raw);
    // Recovery may create an absent active store, never replace a concurrent one.
    phase("legacy-archive.source-replace");
    Rename(replacement.file.value, source, kStore, !recovery_only);
    replacement.committed = true;
  };
  bool active_exists = false;
  try {
    phase("legacy-archive.source-open");
    Handle original(OpenRelative(source, kStore, GENERIC_READ | READ_CONTROL, kSharing, FILE_OPEN, false));
    const auto info = Info(original.value, false);
    active_exists = true;
    const auto raw = read_bounded(original.value);
    bool changed = false;
    const auto clean = Scrub(raw, &changed);
    if (changed) {
      Require(!(info.dwFileAttributes & FILE_ATTRIBUTE_READONLY), ERROR_ACCESS_DENIED);
      archive_bytes(raw);
      replace(original.value, kStore, raw, clean, false);
    }
  } catch (const Failure& failure) {
    if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw;
    // A missing source at open is ordinary; disappearance during replacement
    // must not turn a failed transaction into a successful admission.
    Require(!active_exists, ERROR_RETRY);
  }
  for (const auto& name : recovery) {
    Handle original(OpenRelative(source, name, GENERIC_READ | READ_CONTROL | DELETE,
        kSharing, FILE_OPEN, false));
    Info(original.value, false);
    const auto raw = read_bounded(original.value);
    if (Sealed(raw)) continue;  // Already protected; retain exact recovery bytes.
    archive_bytes(raw);  // Durable private copy precedes every visible change.
    if (!active_exists && _wcsicmp(name.c_str(), L".gesher-keystore.tmp") == 0) {
      bool changed = false;
      const auto clean = Scrub(raw, &changed);  // Unknown/corrupt recovery fails closed.
      replace(original.value, name, raw, clean, true);
      active_exists = true;
    }
    recheck(original.value, name, raw);
    FILE_DISPOSITION_INFO erase{TRUE};
    Win(SetFileInformationByHandle(original.value, FileDispositionInfo, &erase, sizeof(erase)));
  }
  return ERROR_SUCCESS;
} catch (const Failure& failure) {
  return failure.code;
} catch (const std::bad_alloc&) {
  return ERROR_NOT_ENOUGH_MEMORY;
} catch (...) {
  return ERROR_GEN_FAILURE;
}

}  // namespace gesher::keystore
