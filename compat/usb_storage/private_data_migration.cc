// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "private_data_migration.h"
#include "protected_runtime_wire.h"
#include "private_assets_internal.h"
#include "portable_data_cipher.h"
#include "portable_profile.h"
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <wincrypt.h>
#include <winioctl.h>
#include <winternl.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

namespace gesher::usb_storage {
namespace {
struct Failure { DWORD code; bool delete_pending = false; };
void Need(bool ok, DWORD code = ERROR_INVALID_DATA) { if (!ok) throw Failure{code}; }
void Win(bool ok) { if (!ok) throw Failure{GetLastError()}; }
struct Handle {
  HANDLE value = INVALID_HANDLE_VALUE;
  Handle() = default;
  explicit Handle(HANDLE raw) : value(raw) {}
  Handle(Handle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
  Handle& operator=(Handle&& other) noexcept { if (this != &other) { close(); value = std::exchange(other.value, INVALID_HANDLE_VALUE); } return *this; }
  Handle(const Handle&) = delete;
  ~Handle() { close(); }
  void close() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); value = INVALID_HANDLE_VALUE; }
};
struct Local { void* value = nullptr; ~Local() { if (value) LocalFree(value); } };
struct Secret {
  DATA_BLOB blob{};
  ~Secret() { if (blob.pbData) { SecureZeroMemory(blob.pbData, blob.cbData); LocalFree(blob.pbData); } }
};
DWORD NativeError(NTSTATUS status) {
  using Convert = ULONG (NTAPI*)(NTSTATUS);
  auto convert = reinterpret_cast<Convert>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
  return convert ? convert(status) : ERROR_GEN_FAILURE;
}
std::vector<BYTE> User(HANDLE token) {
  DWORD size = 0; GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  Need(GetLastError() == ERROR_INSUFFICIENT_BUFFER && size <= 65536);
  std::vector<BYTE> result(size);
  Win(GetTokenInformation(token, TokenUser, result.data(), size, &size));
  Need(IsValidSid(reinterpret_cast<TOKEN_USER*>(result.data())->User.Sid));
  return result;
}
std::wstring SidText(PSID sid) {
  Local text; Win(ConvertSidToStringSidW(sid, reinterpret_cast<LPWSTR*>(&text.value)));
  return static_cast<wchar_t*>(text.value);
}
std::wstring Full(const std::wstring& path) {
  Need(path.size() >= 3 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/'), ERROR_INVALID_NAME);
  DWORD size = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
  Need(size && size <= 32768, ERROR_INVALID_NAME);
  std::wstring result(size, 0);
  const auto count = GetFullPathNameW(path.c_str(), size, result.data(), nullptr);
  Need(count && count < size, ERROR_INVALID_NAME); result.resize(count);
  while (result.size() > 3 && result.back() == L'\\') result.pop_back();
  Need(result.size() > 3, ERROR_INVALID_NAME);
  return result;
}
bool Under(std::wstring_view child, std::wstring_view parent) {
  return child.size() >= parent.size() && _wcsnicmp(child.data(), parent.data(), parent.size()) == 0 &&
      (child.size() == parent.size() || child[parent.size()] == L'\\');
}
HANDLE Open(HANDLE parent, std::wstring_view name, DWORD access, ULONG disposition, bool directory,
            DWORD sharing = FILE_SHARE_READ, void* descriptor = nullptr) {
  using Create = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
      PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
  auto create = reinterpret_cast<Create>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile"));
  Need(create != nullptr, ERROR_NOT_SUPPORTED);
  Need(name.size() <= 16383 && name.find(L'\0') == name.npos, ERROR_INVALID_NAME);
  UNICODE_STRING text{static_cast<USHORT>(name.size() * 2), static_cast<USHORT>(name.size() * 2), const_cast<wchar_t*>(name.data())};
  OBJECT_ATTRIBUTES attributes{}; InitializeObjectAttributes(&attributes, &text, OBJ_CASE_INSENSITIVE, parent, descriptor);
  IO_STATUS_BLOCK io{}; HANDLE result = INVALID_HANDLE_VALUE;
  const auto status = create(&result, access | SYNCHRONIZE, &attributes, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
      sharing, disposition, FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT |
      (directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE), nullptr, 0);
  if (status < 0) throw Failure{NativeError(status), status == static_cast<NTSTATUS>(0xc0000056u)};
  return result;
}
constexpr DWORD kReparseTagLxFifo = 0x80000024;  // IO_REPARSE_TAG_LX_FIFO (ADR 0097)
bool IsFifo(HANDLE file) {
  FILE_ATTRIBUTE_TAG_INFO tag{};
  return GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag, sizeof(tag)) &&
         (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
         !(tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
         tag.ReparseTag == kReparseTagLxFifo;
}
void SetFifo(HANDLE file) {
  struct { DWORD tag; WORD length, reserved; } reparse{kReparseTagLxFifo, 0, 0};
  DWORD returned = 0;
  Win(DeviceIoControl(file, FSCTL_SET_REPARSE_POINT, &reparse, sizeof(reparse), nullptr, 0, &returned, nullptr));
}
BY_HANDLE_FILE_INFORMATION Info(HANDLE file, bool directory, bool allow_fifo = false, bool* is_fifo = nullptr) {
  BY_HANDLE_FILE_INFORMATION info{};
  Need(GetFileType(file) == FILE_TYPE_DISK, ERROR_INVALID_HANDLE);
  Win(GetFileInformationByHandle(file, &info));
  const bool reparse = (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  const bool fifo = reparse && !directory && allow_fifo && IsFifo(file);
  Need(!reparse || fifo, ERROR_CANT_ACCESS_FILE);
  Need(bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == directory, ERROR_DIRECTORY);
  Need(directory || info.nNumberOfLinks == 1, ERROR_TOO_MANY_LINKS);
  if (is_fifo) *is_fifo = fifo;
  return info;
}
FILE_ID_INFO Id(HANDLE file) { FILE_ID_INFO id{}; Win(GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof(id))); return id; }
bool Same(const FILE_ID_INFO& a, const FILE_ID_INFO& b) { return a.VolumeSerialNumber == b.VolumeSerialNumber && !std::memcmp(a.FileId.Identifier, b.FileId.Identifier, 16); }
struct Chain {
  std::vector<Handle> pins;
  explicit Chain(const std::wstring& path, DWORD leaf_access, DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE) {
    Handle root(CreateFileW(path.substr(0, 3).c_str(), FILE_READ_ATTRIBUTES | FILE_TRAVERSE,
        sharing, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    Win(root.value != INVALID_HANDLE_VALUE); Info(root.value, true); pins.push_back(std::move(root));
    size_t at = 3;
    while (at < path.size()) {
      const size_t slash = path.find(L'\\', at), end = slash == path.npos ? path.size() : slash;
      Need(end > at, ERROR_INVALID_NAME);
      const DWORD access = end == path.size() ? leaf_access : FILE_READ_ATTRIBUTES | FILE_TRAVERSE;
      Handle next(Open(pins.back().value, std::wstring_view(path).substr(at, end - at), access,
          FILE_OPEN, true, sharing));
      Info(next.value, true); pins.push_back(std::move(next)); at = end + 1;
    }
  }
  HANDLE get() const { return pins.back().value; }
};
std::vector<std::wstring> Children(HANDLE directory) {
  alignas(FILE_ID_BOTH_DIR_INFO) std::array<BYTE, 16384> buffer{};
  std::vector<std::wstring> names; bool restart = true;
  for (;;) {
    if (!GetFileInformationByHandleEx(directory, restart ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
        buffer.data(), static_cast<DWORD>(buffer.size()))) {
      if (GetLastError() == ERROR_NO_MORE_FILES) break;
      throw Failure{GetLastError()};
    }
    restart = false; size_t offset = 0;
    for (;;) {
      Need(offset <= buffer.size() - offsetof(FILE_ID_BOTH_DIR_INFO, FileName));
      const auto* item = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(buffer.data() + offset);
      Need(item->FileNameLength % 2 == 0 && item->FileNameLength <= buffer.size() - offset - offsetof(FILE_ID_BOTH_DIR_INFO, FileName));
      std::wstring name(item->FileName, item->FileNameLength / 2);
      if (name != L"." && name != L"..") {
        Need(name.find_first_of(L"\\/:") == name.npos && !name.empty(), ERROR_INVALID_NAME);
        Need(names.size() < 100000, ERROR_BUFFER_OVERFLOW); names.push_back(std::move(name));
      }
      if (!item->NextEntryOffset) break;
      Need(item->NextEntryOffset >= offsetof(FILE_ID_BOTH_DIR_INFO, FileName) && item->NextEntryOffset <= buffer.size() - offset);
      offset += item->NextEntryOffset;
    }
  }
  std::sort(names.begin(), names.end()); return names;
}
struct Security {
  Local sd; PSID private_sid; PSID server_sid;
  explicit Security(PSID sid, PSID server = nullptr) : private_sid(sid), server_sid(server) {
    Need(!server_sid || IsValidSid(server_sid), ERROR_INVALID_SID);
    auto sddl = L"O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" + SidText(sid) + L")";
    if (server_sid && !EqualSid(server_sid, private_sid)) sddl += L"(A;OICI;FA;;;" + SidText(server_sid) + L")";
    sddl += L"(A;OICI;RC;;;OW)S:(ML;OICI;NW;;;LW)";
    Win(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
        reinterpret_cast<PSECURITY_DESCRIPTOR*>(&sd.value), nullptr));
  }
  void Seal(HANDLE file) const {
    BOOL ignored = FALSE, present = FALSE; PSID owner = nullptr; PACL acl = nullptr;
    Win(GetSecurityDescriptorOwner(sd.value, &owner, &ignored));
    Win(GetSecurityDescriptorDacl(sd.value, &present, &acl, &ignored)); Need(present && acl);
    const auto status = SetSecurityInfo(file, SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        owner, nullptr, acl, nullptr);
    Need(status == ERROR_SUCCESS, status);
  }
  void Verify(HANDLE file, bool fresh_private_object = false,
              const char** startup_stage = nullptr, bool parent = false) const {
    const auto mark = [startup_stage](const char* name) { if (startup_stage) *startup_stage = name; };
    Local descriptor; PSID owner = nullptr; PACL acl = nullptr;
    mark(parent ? "data.private-system-view.parent-directory.parent-security-query" : "data.private-system-view.parent-directory.child-security-query");
    const auto status = GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        &owner, nullptr, &acl, nullptr, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value));
    Need(status == ERROR_SUCCESS, status);
    mark(parent ? "data.private-system-view.parent-directory.parent-owner" : "data.private-system-view.parent-directory.child-owner");
    Need(owner && (IsWellKnownSid(owner, WinLocalSystemSid) || (fresh_private_object && EqualSid(owner, private_sid))), ERROR_ACCESS_DENIED);
    mark(parent ? "data.private-system-view.parent-directory.parent-acl" : "data.private-system-view.parent-directory.child-acl");
    Need(acl && IsValidAcl(acl), ERROR_ACCESS_DENIED);
    SECURITY_DESCRIPTOR_CONTROL control{}; DWORD revision = 0;
    mark(parent ? "data.private-system-view.parent-directory.parent-control-query" : "data.private-system-view.parent-directory.child-control-query");
    Win(GetSecurityDescriptorControl(descriptor.value, &control, &revision));
    mark(parent ? "data.private-system-view.parent-directory.parent-protection" : "data.private-system-view.parent-directory.child-protection");
    Need(fresh_private_object || (control & SE_DACL_PROTECTED), ERROR_ACCESS_DENIED);
    for (DWORD i = 0; i < acl->AceCount; ++i) {
      mark(parent ? "data.private-system-view.parent-directory.parent-ace-query" : "data.private-system-view.parent-directory.child-ace-query");
      void* raw = nullptr; Win(GetAce(acl, i, &raw)); const auto* header = static_cast<ACE_HEADER*>(raw);
      if (header->AceType == ACCESS_DENIED_ACE_TYPE) continue;
      mark(parent ? "data.private-system-view.parent-directory.parent-ace-type" : "data.private-system-view.parent-directory.child-ace-type");
      Need(header->AceType == ACCESS_ALLOWED_ACE_TYPE, ERROR_ACCESS_DENIED);
      const PSID trustee = const_cast<DWORD*>(&static_cast<const ACCESS_ALLOWED_ACE*>(raw)->SidStart);
      mark(parent ? "data.private-system-view.parent-directory.parent-ace-principal" : "data.private-system-view.parent-directory.child-ace-principal");
      Need(IsValidSid(trustee) && (IsWellKnownSid(trustee, WinLocalSystemSid) ||
          IsWellKnownSid(trustee, WinBuiltinAdministratorsSid) || IsWellKnownSid(trustee, WinCreatorOwnerRightsSid) ||
          EqualSid(trustee, private_sid) || (server_sid && EqualSid(trustee, server_sid))), ERROR_ACCESS_DENIED);
    }
  }
};
struct Digest {
  BCRYPT_ALG_HANDLE algorithm = nullptr; BCRYPT_HASH_HANDLE hash = nullptr;
  Digest() { Need(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0); Need(BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0); }
  ~Digest() { if (hash) BCryptDestroyHash(hash); if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0); }
  void Add(const void* data, size_t bytes) { Need(bytes <= std::numeric_limits<ULONG>::max()); if (bytes) Need(BCryptHashData(hash, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(bytes), 0) >= 0); }
  std::array<BYTE, 32> Finish() { std::array<BYTE, 32> result{}; Need(BCryptFinishHash(hash, result.data(), 32, 0) >= 0); return result; }
};
void Rewind(HANDLE file) { LARGE_INTEGER zero{}; Win(SetFilePointerEx(file, zero, nullptr, FILE_BEGIN)); }
uint64_t Size(HANDLE file) { LARGE_INTEGER size{}; Win(GetFileSizeEx(file, &size)); Need(size.QuadPart >= 0); return static_cast<uint64_t>(size.QuadPart); }
std::vector<BYTE> ReadSmall(HANDLE file) {
  const auto size = Size(file); Need(size <= 16 * 1024 * 1024, ERROR_FILE_TOO_LARGE);
  std::vector<BYTE> result(static_cast<size_t>(size)); Rewind(file); size_t at = 0;
  while (at < result.size()) { DWORD read = 0; Win(ReadFile(file, result.data() + at, static_cast<DWORD>(result.size() - at), &read, nullptr)); Need(read != 0, ERROR_HANDLE_EOF); at += read; }
  return result;
}
std::array<BYTE, 32> HashFile(HANDLE file, const std::function<bool()>& cancelled = {}) {
  Rewind(file); Digest hash; std::array<BYTE, 65536> buffer{};
  for (;;) { Need(!cancelled || !cancelled(), ERROR_CANCELLED); DWORD read = 0; Win(ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)); if (!read) break; hash.Add(buffer.data(), read); }
  return hash.Finish();
}
void Write(HANDLE file, std::span<const BYTE> bytes) {
  Rewind(file); size_t at = 0;
  while (at < bytes.size()) { DWORD wrote = 0; Win(WriteFile(file, bytes.data() + at, static_cast<DWORD>(std::min<size_t>(bytes.size() - at, 65536)), &wrote, nullptr)); Need(wrote != 0, ERROR_WRITE_FAULT); at += wrote; }
  Win(SetEndOfFile(file)); Win(FlushFileBuffers(file));
}
void CopyStream(HANDLE input, HANDLE output) {
  Rewind(input); Rewind(output); std::array<BYTE, 65536> buffer{};
  for (;;) { DWORD count = 0; Win(ReadFile(input, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)); if (!count) break;
    DWORD done = 0; while (done < count) { DWORD wrote = 0; Win(WriteFile(output, buffer.data() + done, count - done, &wrote, nullptr)); Need(wrote != 0, ERROR_WRITE_FAULT); done += wrote; } }
  Win(SetEndOfFile(output)); Win(FlushFileBuffers(output)); Need(HashFile(input) == HashFile(output), ERROR_CRC);
}
std::vector<BYTE> Eas(HANDLE file) {
  using Query = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, BOOLEAN, PVOID, ULONG, PULONG, BOOLEAN);
  auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryEaFile")); Need(query != nullptr, ERROR_NOT_SUPPORTED);
  std::vector<BYTE> buffer(65536); IO_STATUS_BLOCK io{};
  const auto status = query(file, &io, buffer.data(), static_cast<ULONG>(buffer.size()), FALSE, nullptr, 0, nullptr, TRUE);
  if (status == static_cast<NTSTATUS>(0xc0000052u)) return {}; // STATUS_NO_EAS_ON_FILE
  if (status < 0) throw Failure{NativeError(status)};
  Need(io.Information <= buffer.size()); buffer.resize(io.Information); return buffer;
}
void CopyEas(HANDLE input, HANDLE output) {
  const auto bytes = Eas(input);
  if (!bytes.empty()) {
    using Set = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);
    auto set = reinterpret_cast<Set>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetEaFile")); Need(set != nullptr, ERROR_NOT_SUPPORTED);
    IO_STATUS_BLOCK io{}; const auto status = set(output, &io, const_cast<BYTE*>(bytes.data()), static_cast<ULONG>(bytes.size()));
    if (status < 0) throw Failure{NativeError(status)};
  }
  Need(Eas(output) == bytes, ERROR_CRC);
}
std::vector<std::wstring> Streams(HANDLE file) {
  std::vector<BYTE> buffer(65536);
  if (!GetFileInformationByHandleEx(file, FileStreamInfo, buffer.data(), static_cast<DWORD>(buffer.size()))) {
    const DWORD error = GetLastError(); FILE_BASIC_INFO basic{};
    if (error == ERROR_HANDLE_EOF && GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) && (basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return {};
    throw Failure{error};
  }
  std::vector<std::wstring> result; size_t at = 0;
  for (;;) {
    Need(at <= buffer.size() - offsetof(FILE_STREAM_INFO, StreamName));
    const auto* stream = reinterpret_cast<const FILE_STREAM_INFO*>(buffer.data() + at);
    Need(stream->StreamNameLength % 2 == 0 && stream->StreamNameLength <= buffer.size() - at - offsetof(FILE_STREAM_INFO, StreamName));
    std::wstring name(stream->StreamName, stream->StreamNameLength / 2);
    Need(name.starts_with(L":") && name.ends_with(L":$DATA") && name.find_first_of(L"\\/") == name.npos, ERROR_NOT_SUPPORTED);
    if (name != L"::$DATA") { Need(result.size() < 1024, ERROR_BUFFER_OVERFLOW); result.push_back(std::move(name)); }
    if (!stream->NextEntryOffset) break;
    Need(stream->NextEntryOffset >= offsetof(FILE_STREAM_INFO, StreamName) && stream->NextEntryOffset <= buffer.size() - at); at += stream->NextEntryOffset;
  }
  std::sort(result.begin(), result.end()); return result;
}
const char* Purpose(const std::vector<BYTE>& record) {
  Need(record.size() > 4);
  if (!std::memcmp(record.data(), "GKP1", 4)) return "Gesher AndroidKeyStore GKP1";
  if (!std::memcmp(record.data(), "GAC2", 4)) return "Gesher account store v1";
  throw Failure{ERROR_INVALID_DATA};
}
void Unprotect(HANDLE token, const std::vector<BYTE>& record, Secret* plaintext) {
  const char* purpose = Purpose(record);
  DATA_BLOB source{static_cast<DWORD>(record.size() - 4), const_cast<BYTE*>(record.data() + 4)};
  DATA_BLOB entropy{static_cast<DWORD>(std::strlen(purpose)), reinterpret_cast<BYTE*>(const_cast<char*>(purpose))};
  Win(ImpersonateLoggedOnUser(token));
  const BOOL ok = CryptUnprotectData(&source, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &plaintext->blob);
  const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
  if (!RevertToSelf()) std::abort(); Need(ok, error);
}
bool CryptoName(std::wstring_view relative) {
  const auto lower = [](std::wstring_view text) {
    std::wstring value(text);
    for (auto& ch : value) if (ch >= L'A' && ch <= L'Z') ch += L'a' - L'A';
    return value;
  };
  const auto slash = relative.find_last_of(L'\\');
  const auto leaf = lower(relative.substr(slash == relative.npos ? 0 : slash + 1));
  // Windows filename aliases must not turn a known DPAPI store into an opaque
  // copy that cannot be opened under the destination private identity.
  const auto system = relative.size() <= 32 ? lower(relative) : std::wstring{};
  return leaf == L".gesher-keystore" || leaf.starts_with(L".gesher-keystore.") ||
      (leaf.starts_with(L".gesher-keystore-") && leaf.ends_with(L".tmp")) ||
      (leaf.starts_with(L".gesher-key-") && leaf.ends_with(L".tmp")) ||
      system == L"system\\accounts.sealed" || system == L"system\\accounts.sealed.tmp";
}
bool Encrypted(HANDLE file, std::wstring_view relative) {
  if (!CryptoName(relative)) return false;
  Rewind(file); std::array<char, 4> magic{}; DWORD bytes = 0; Win(ReadFile(file, magic.data(), 4, &bytes, nullptr));
  return bytes == 4 && (!std::memcmp(magic.data(), "GKP1", 4) || !std::memcmp(magic.data(), "GAC2", 4));
}
struct Stream { std::wstring name; Handle file; };
struct Node { Handle file; std::vector<Stream> streams; size_t parent = 0; std::wstring leaf, relative; bool directory = true; FILE_ID_INFO id{}; bool readonly_snapshot = false; bool fifo = false; };
std::vector<Node> Inventory(HANDLE root, const std::function<bool(std::wstring_view)>& retired = {}, bool writable = false,
    const std::function<bool(HANDLE, std::wstring_view, std::wstring_view)>& readonly_intent = {}, HANDLE authorize_token = nullptr,
    bool immutable = false, const std::function<bool(std::wstring_view)>& omit = {}, const std::function<bool()>& cancelled = {}) {
  std::vector<Node> result;
  // Directory streams are unsupported throughout the tree, including its
  // retained root. Never commit a migration that leaves an old root ADS behind.
  Need(Streams(root).empty(), ERROR_NOT_SUPPORTED);
  HANDLE copy = nullptr; Win(DuplicateHandle(GetCurrentProcess(), root, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS));
  result.push_back({Handle(copy), {}, 0, {}, {}, true, Id(root)});
  uint64_t bytes = 0; size_t handles = 1;
  for (size_t parent = 0; parent < result.size(); ++parent) {
    if (!result[parent].directory) continue;
    const auto names = Children(result[parent].file.value);
    for (const auto& leaf : names) {
      Need(!cancelled || !cancelled(), ERROR_CANCELLED);
      Need(result.size() < 100000, ERROR_BUFFER_OVERFLOW);
      const auto relative = result[parent].relative.empty() ? leaf : result[parent].relative + L"\\" + leaf;
      Need(std::count(relative.begin(), relative.end(), L'\\') <= 128, ERROR_BUFFER_OVERFLOW);
      if (omit && omit(relative)) continue;
      Handle file; bool directory = false, readonly_snapshot = false; FILE_ID_INFO authorized{};
      if (authorize_token) {
        Win(ImpersonateLoggedOnUser(authorize_token));
        try {
          // Generic read proves the actual desktop caller can read this exact
          // object, not merely its user-selected ancestor or an admin path.
          Handle readable;
          try { readable.value = Open(result[parent].file.value, leaf, GENERIC_READ, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE); }
          catch (const Failure& failure) { if (failure.code != ERROR_DIRECTORY) throw; readable.value = Open(result[parent].file.value, leaf, GENERIC_READ, FILE_OPEN, false, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE); }
          authorized = Id(readable.value);
        } catch (...) { if (!RevertToSelf()) std::abort(); throw; }
        if (!RevertToSelf()) std::abort();
      }
      try { file.value = Open(result[parent].file.value, leaf, immutable ? GENERIC_READ : FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA |
          READ_CONTROL | WRITE_DAC | WRITE_OWNER | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | DELETE, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE); directory = true; }
      catch (const Failure& failure) {
        if (failure.delete_pending && retired && retired(relative)) continue;
        if (failure.code != ERROR_DIRECTORY) throw;
        if (writable && readonly_intent) readonly_snapshot = readonly_intent(result[parent].file.value, leaf, relative);
        file.value = Open(result[parent].file.value, leaf, immutable ? GENERIC_READ : GENERIC_READ | (writable ? GENERIC_WRITE : 0) | READ_CONTROL | WRITE_DAC | WRITE_OWNER | FILE_WRITE_ATTRIBUTES | DELETE, FILE_OPEN, false, immutable ? FILE_SHARE_READ : 0);
      }
      bool fifo = false;
      Info(file.value, directory, /*allow_fifo=*/true, &fifo);
      if (!directory) { const auto size = Size(file.value); Need(size <= (512ULL << 30) - bytes, ERROR_FILE_TOO_LARGE); bytes += size; }
      const auto id = Id(file.value); if (authorize_token) Need(Same(authorized, id), ERROR_NOT_SAME_OBJECT);
      std::vector<Stream> streams;
      const auto names = Streams(file.value);
      Need(!directory || names.empty(), ERROR_NOT_SUPPORTED);
      Need(names.size() + 1 <= 100000 - handles, ERROR_BUFFER_OVERFLOW); handles += names.size() + 1;
      for (const auto& name : names) {
        Handle stream(Open(result[parent].file.value, leaf + name, GENERIC_READ | (writable ? GENERIC_WRITE : 0), FILE_OPEN, false, immutable ? FILE_SHARE_READ : FILE_SHARE_DELETE));
        const auto size = Size(stream.value); Need(size <= (512ULL << 30) - bytes, ERROR_FILE_TOO_LARGE); bytes += size;
        streams.push_back({name, std::move(stream)});
      }
      result.push_back({std::move(file), std::move(streams), parent, leaf, relative, directory, id, readonly_snapshot, fifo});
    }
  }
  return result;
}
std::array<BYTE, 32> InventoryDigest(const std::vector<Node>& nodes, bool identities = true,
                                     const char** source_stage = nullptr) {
  Digest hash;
  for (const auto& node : nodes) {
    hash.Add(node.relative.c_str(), (node.relative.size() + 1) * sizeof(wchar_t)); if (identities) hash.Add(&node.id, sizeof(node.id));
    // Version-2 journals already contain this digest for regular files and
    // directories. Keep their byte sequence unchanged so interrupted migrations
    // can resume after an upgrade; only the newly supported FIFO kind adds a tag.
    if (node.fifo) hash.Add(&kReparseTagLxFifo, sizeof(kReparseTagLxFifo));
    const auto ea = Eas(node.file.value); hash.Add(ea.data(), ea.size());
    if (!node.directory) { const auto bytes = HashFile(node.file.value); hash.Add(bytes.data(), bytes.size()); }
    if (Streams(node.file.value).size() != node.streams.size()) {
      if (source_stage) *source_stage = "data.private-migration.source-streams-changed";
      throw Failure{ERROR_RETRY};
    }
    for (const auto& stream : node.streams) { hash.Add(stream.name.c_str(), (stream.name.size() + 1) * 2); const auto bytes = HashFile(stream.file.value); hash.Add(bytes.data(), bytes.size()); }
  }
  return hash.Finish();
}
void Rename(HANDLE file, HANDLE parent, const std::wstring& leaf, bool replace = false) {
  Need(!leaf.empty() && leaf.size() <= 255 && leaf != L"." && leaf != L".." &&
      leaf.find_first_of(L"\\/:\0", 0, 4) == leaf.npos, ERROR_INVALID_NAME);
  using Set = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
  const auto set = reinterpret_cast<Set>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile"));
  Need(set != nullptr, ERROR_NOT_SUPPORTED);
  const size_t bytes = offsetof(FILE_RENAME_INFO, FileName) + leaf.size() * sizeof(wchar_t);
  std::vector<BYTE> buffer(bytes); auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
  info->ReplaceIfExists = replace ? TRUE : FALSE; info->RootDirectory = parent; info->FileNameLength = static_cast<DWORD>(leaf.size() * 2);
  std::memcpy(info->FileName, leaf.data(), leaf.size() * 2);
  // The Win32 wrapper rejects this relative target with ERROR_INVALID_PARAMETER.
  // Keep the already authenticated parent handle rather than reconstructing a
  // DOS path that could resolve through a replaced directory.
  IO_STATUS_BLOCK io{};
  const auto status = set(file, &io, info, static_cast<ULONG>(buffer.size()),
      static_cast<FILE_INFORMATION_CLASS>(10));  // FileRenameInformation.
  if (status < 0) throw Failure{NativeError(status)};
}
struct Journal { uint32_t magic = 0x314d4447, version = 2, phase = 1, reserved = 0; FILE_ID_INFO source{}, recovery{}, target{}; std::array<BYTE, 32> inventory{}, content{}, manifest{}; };
std::wstring Hex(const BYTE* bytes, size_t count) {
  constexpr wchar_t digits[] = L"0123456789abcdef"; std::wstring text;
  for (size_t i = 0; i < count; ++i) { text += digits[bytes[i] >> 4]; text += digits[bytes[i] & 15]; } return text;
}
void Save(HANDLE file, const Journal& journal) { Write(file, {reinterpret_cast<const BYTE*>(&journal), sizeof(journal)}); }
}  // namespace

DWORD RewrapPrivateDataBlob(HANDLE desktop_token, HANDLE private_token,
    const std::vector<BYTE>& record, std::vector<BYTE>* result) try {
  Need(desktop_token && private_token && result && result->empty() && record.size() <= 16 * 1024 * 1024, ERROR_INVALID_PARAMETER);
  Secret plaintext, ciphertext; Unprotect(desktop_token, record, &plaintext);
  const char* purpose = Purpose(record);
  DATA_BLOB entropy{static_cast<DWORD>(std::strlen(purpose)), reinterpret_cast<BYTE*>(const_cast<char*>(purpose))};
  Win(ImpersonateLoggedOnUser(private_token));
  const BOOL ok = CryptProtectData(&plaintext.blob, L"Gesher private identity migration", &entropy,
      nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &ciphertext.blob);
  const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
  if (!RevertToSelf()) std::abort(); Need(ok, error);
  Need(ciphertext.blob.cbData <= 16 * 1024 * 1024 - 4, ERROR_FILE_TOO_LARGE);
  result->insert(result->end(), record.begin(), record.begin() + 4);
  result->insert(result->end(), ciphertext.blob.pbData, ciphertext.blob.pbData + ciphertext.blob.cbData);
  Secret verified; Unprotect(private_token, *result, &verified);
  Need(verified.blob.cbData == plaintext.blob.cbData &&
      !std::memcmp(verified.blob.pbData, plaintext.blob.pbData, plaintext.blob.cbData), ERROR_CRC);
  return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; }
  catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

namespace {
HANDLE SourceCrypto(const PrivateDataMigration& value) { return value.crypto_source_token ? value.crypto_source_token : value.desktop_token; }
HANDLE TargetCrypto(const PrivateDataMigration& value) { return value.crypto_target_token ? value.crypto_target_token : value.private_token; }
HANDLE SourceAuthorization(const PrivateDataMigration& value) { return value.source_authorization_token ? value.source_authorization_token : value.desktop_token; }
// The identity behind token must be able to read this exact source directory,
// not merely be the user who asked for the migration. By default it must also
// reach the directory through every ancestor from the drive root. A directory
// under the sealed private realm (parent_private) sits below a parent that only
// the service may open, so a desktop identity can never traverse to it. It is
// then proven on the directory itself, opened by name relative to the parent
// handle this service already pins, and the result must be the same object.
void AuthorizeSource(const Chain& source, const std::wstring& path, HANDLE token, bool parent_private) {
  Win(ImpersonateLoggedOnUser(token));
  try {
    if (parent_private) {
      const size_t slash = path.rfind(L'\\');
      Need(source.pins.size() >= 2 && slash != path.npos && slash + 1 < path.size(), ERROR_INVALID_NAME);
      Handle readable(Open(source.pins[source.pins.size() - 2].value, std::wstring_view(path).substr(slash + 1),
          GENERIC_READ, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE));
      Info(readable.value, true); Need(Same(Id(readable.value), Id(source.get())), ERROR_NOT_SAME_OBJECT);
    } else {
      Chain readable(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
      Need(Same(Id(readable.get()), Id(source.get())), ERROR_NOT_SAME_OBJECT);
    }
  } catch (...) { if (!RevertToSelf()) std::abort(); throw; }
  if (!RevertToSelf()) std::abort();
}
void ClearReadOnly(HANDLE file) {
  FILE_BASIC_INFO basic{}; Win(GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)));
  if (basic.FileAttributes & FILE_ATTRIBUTE_READONLY) {
    basic.FileAttributes &= ~(FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_REPARSE_POINT);
    // Zero means "leave attributes unchanged", including READONLY on a FIFO
    // with no other settable attributes. NORMAL explicitly clears those flags.
    if (!basic.FileAttributes) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    Win(SetFileInformationByHandle(file, FileBasicInfo, &basic, sizeof(basic)));
  }
}
// Each destination is newly created with the private descriptor; legacy ACEs
// are never copied. The source handles remain exclusive throughout verification.
void CopyTree(const std::vector<Node>& nodes, HANDLE root, const Security& security,
    const PrivateDataMigration& migration, bool rewrap, const std::function<bool(std::wstring_view)>& omit = {}) {
  const auto mark = [&migration](const char* phase) { if (migration.diagnostic_stage) *migration.diagnostic_stage = phase; };
  mark("data.private-migration.copy.root-duplicate");
  std::vector<Handle> destinations; HANDLE duplicate = nullptr;
  Win(DuplicateHandle(GetCurrentProcess(), root, GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS)); destinations.emplace_back(duplicate);
  for (size_t i = 1; i < nodes.size(); ++i) {
    const auto& node = nodes[i];
    const DWORD access = node.directory ? FILE_ALL_ACCESS : GENERIC_READ | GENERIC_WRITE | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | READ_CONTROL;
    // Reopen an interrupted read-only staging object for attribute reset first.
    mark("data.private-migration.copy.interrupted-metadata");
    try { Handle old(Open(destinations[node.parent].value, node.leaf, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | READ_CONTROL, FILE_OPEN, node.directory)); security.Verify(old.value); ClearReadOnly(old.value); }
    catch (const Failure& failure) { if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw; }
    mark("data.private-migration.copy.output-open");
    Handle output(Open(destinations[node.parent].value, node.leaf, access, FILE_OPEN_IF, node.directory,
        FILE_SHARE_READ | FILE_SHARE_WRITE, security.sd.value));
    mark("data.private-migration.copy.output-security");
    bool existing_fifo = false;
    Info(output.value, node.directory, node.fifo, &existing_fifo); security.Verify(output.value);
    if (!node.directory) {
      if (!node.fifo && rewrap && Encrypted(node.file.value, node.relative)) {
        mark("data.private-migration.copy.rewrap");
        const auto raw = ReadSmall(node.file.value); std::vector<BYTE> rewrapped;
        const auto status = RewrapPrivateDataBlob(SourceCrypto(migration), TargetCrypto(migration), raw, &rewrapped); Need(status == ERROR_SUCCESS, status); Write(output.value, rewrapped);
      } else { mark("data.private-migration.copy.stream"); CopyStream(node.file.value, output.value); }
      if (node.fifo) {
        if (!existing_fifo) SetFifo(output.value);
        Need(IsFifo(output.value), ERROR_CRC);
      }
      for (const auto& stream : node.streams) {
        mark("data.private-migration.copy.alternate-stream");
        Handle output_stream(Open(destinations[node.parent].value, node.leaf + stream.name, GENERIC_READ | GENERIC_WRITE,
            FILE_OPEN_IF, false, FILE_SHARE_READ | FILE_SHARE_WRITE)); CopyStream(stream.file.value, output_stream.value);
      }
      mark("data.private-migration.copy.stream-inventory");
      const auto streams = Streams(output.value); Need(streams.size() == node.streams.size(), ERROR_CRC);
      for (size_t n = 0; n < streams.size(); ++n) Need(streams[n] == node.streams[n].name, ERROR_CRC);
    }
    mark("data.private-migration.copy.extended-attributes");
    CopyEas(node.file.value, output.value); destinations.push_back(std::move(output));
  }
  mark("data.private-migration.copy.root-extended-attributes");
  CopyEas(nodes[0].file.value, root);
  for (size_t i = nodes.size(); i-- > 0;) {
    if (nodes[i].directory) {
      mark("data.private-migration.copy.directory-inventory");
      auto source = Children(nodes[i].file.value), destination = Children(destinations[i].value);
      if (omit) {
        const auto ignored = [&](const std::wstring& name) { return omit(nodes[i].relative.empty() ? name : nodes[i].relative + L"\\" + name); };
        std::erase_if(source, ignored); std::erase_if(destination, ignored);
      }
      Need(source == destination, ERROR_RETRY);
    }
    mark("data.private-migration.copy.basic-metadata-query");
    FILE_BASIC_INFO basic{}; Win(GetFileInformationByHandleEx(nodes[i].file.value, FileBasicInfo, &basic, sizeof(basic)));
    if (nodes[i].readonly_snapshot) basic.FileAttributes |= FILE_ATTRIBUTE_READONLY;
    basic.FileAttributes &= ~FILE_ATTRIBUTE_REPARSE_POINT;
    if (!basic.FileAttributes) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    mark("data.private-migration.copy.basic-metadata-publish");
    Win(SetFileInformationByHandle(destinations[i].value, FileBasicInfo, &basic, sizeof(basic)));
  }
}
struct Original { std::wstring relative; FILE_ID_INFO id{}; bool directory; };
std::vector<BYTE> Manifest(const std::vector<Node>& nodes) {
  std::vector<BYTE> bytes;
  for (const auto& node : nodes) {
    const uint32_t length = static_cast<uint32_t>(node.relative.size()), directory = node.directory;
    const size_t addition = 8 + sizeof(node.id) + length * 2;
    Need(bytes.size() + addition <= 16 * 1024 * 1024, ERROR_FILE_TOO_LARGE);
    const size_t at = bytes.size(); bytes.resize(at + addition); BYTE* out = bytes.data() + at;
    std::memcpy(out, &length, 4); std::memcpy(out + 4, &directory, 4); std::memcpy(out + 8, &node.id, sizeof(node.id));
    std::memcpy(out + 8 + sizeof(node.id), node.relative.data(), length * 2);
  }
  return bytes;
}
std::vector<Original> ReadManifest(const std::vector<BYTE>& bytes) {
  std::vector<Original> result; size_t at = 0;
  while (at < bytes.size()) {
    Need(bytes.size() - at >= 8 + sizeof(FILE_ID_INFO)); uint32_t length = 0, directory = 0;
    std::memcpy(&length, bytes.data() + at, 4); std::memcpy(&directory, bytes.data() + at + 4, 4); Need(directory <= 1 && length <= 32768);
    const size_t addition = 8 + sizeof(FILE_ID_INFO) + size_t(length) * 2; Need(addition <= bytes.size() - at);
    Original original{{}, {}, directory != 0}; std::memcpy(&original.id, bytes.data() + at + 8, sizeof(original.id));
    original.relative.resize(length); std::memcpy(original.relative.data(), bytes.data() + at + 8 + sizeof(original.id), length * 2);
    Need(result.size() < 100000); result.push_back(std::move(original)); at += addition;
  }
  Need(!result.empty() && result[0].relative.empty() && result[0].directory); return result;
}
void EraseEas(HANDLE file) {
  auto bytes = Eas(file); if (bytes.empty()) return;
  std::vector<BYTE> deleted; size_t at = 0;
  for (;;) {
    Need(bytes.size() - at >= 8); uint32_t next = 0; std::memcpy(&next, bytes.data() + at, 4);
    const size_t name = bytes[at + 5], length = (8 + name + 1 + 3) & ~size_t(3);
    Need(name && 8 + name + 1 <= bytes.size() - at);
    const size_t out = deleted.size(); deleted.resize(out + length, 0);
    const uint32_t output_next = next ? static_cast<uint32_t>(length) : 0; std::memcpy(deleted.data() + out, &output_next, 4);
    deleted[out + 5] = static_cast<BYTE>(name); std::memcpy(deleted.data() + out + 8, bytes.data() + at + 8, name + 1);
    if (!next) break; Need(next >= 8 + name + 1 && next <= bytes.size() - at); at += next;
  }
  using Set = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);
  auto set = reinterpret_cast<Set>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetEaFile")); Need(set != nullptr, ERROR_NOT_SUPPORTED);
  IO_STATUS_BLOCK io{}; const auto status = set(file, &io, deleted.data(), static_cast<ULONG>(deleted.size()));
  if (status < 0) throw Failure{NativeError(status)}; Need(Eas(file).empty(), ERROR_CRC);
}
void Retire(std::vector<Node>* remaining, const std::vector<Original>& originals, const std::vector<Node>& recovery) {
  for (auto& node : *remaining) {
    const auto found = std::find_if(originals.begin(), originals.end(), [&](const Original& original) { return original.relative == node.relative; });
    Need(found != originals.end() && found->directory == node.directory && Same(found->id, node.id), ERROR_RETRY);
    const auto saved = std::find_if(recovery.begin(), recovery.end(), [&](const Node& original) { return original.relative == node.relative; });
    Need(saved != recovery.end(), ERROR_RETRY);
    const auto ea = Eas(node.file.value); Need(ea.empty() || ea == Eas(saved->file.value), ERROR_RETRY);
    if (!node.directory) Need(Size(node.file.value) == 0 || HashFile(node.file.value) == HashFile(saved->file.value), ERROR_RETRY);
    Need(node.streams.size() == saved->streams.size(), ERROR_RETRY);
    for (size_t i = 0; i < node.streams.size(); ++i) Need(node.streams[i].name == saved->streams[i].name && (Size(node.streams[i].file.value) == 0 || HashFile(node.streams[i].file.value) == HashFile(saved->streams[i].file.value)), ERROR_RETRY);
  }
  // Existing READ_DATA handles blocked Inventory. Scrubbing is necessary as
  // metadata handles can survive delete-pending and be reopened on Windows.
  for (size_t i = remaining->size(); i-- > 1;) {
    auto& node = (*remaining)[i]; EraseEas(node.file.value); if (node.directory) continue;
    // Delete-pending alone still permits ReOpenFile through old metadata handles
    // on Windows. Scrub all streams on the retained exclusive writer handles
    // before requesting deletion; private recovery and target are already durable.
    for (auto& stream : node.streams) Write(stream.file.value, {});
    Write(node.file.value, {}); ClearReadOnly(node.file.value);
    FILE_DISPOSITION_INFO disposition{TRUE}; Win(SetFileInformationByHandle(node.file.value, FileDispositionInfo, &disposition, sizeof(disposition)));
    node.streams.clear(); node.file.close();
  }
  EraseEas((*remaining)[0].file.value);
  for (const auto& directory : *remaining) if (directory.directory) for (const auto& leaf : Children(directory.file.value)) {
    const auto relative = directory.relative.empty() ? leaf : directory.relative + L"\\" + leaf;
    const auto found = std::find_if(originals.begin(), originals.end(), [&](const Original& original) { return original.relative == relative; });
    Need(found != originals.end(), ERROR_RETRY);
    if (!found->directory) {
      try { Handle readable(Open(directory.file.value, leaf, GENERIC_READ, FILE_OPEN, false, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)); throw Failure{ERROR_RETRY}; }
      catch (const Failure& failure) { Need(failure.delete_pending || failure.code == ERROR_FILE_NOT_FOUND, failure.code); }
    }
  }
}
// Phase one can be resumed after a partial seal. Reject a replaced root
// before readonly_intent can record or clear attributes on unrelated files.
std::vector<Node> InventoryMigrationSource(const PrivateDataMigration& migration, HANDLE source,
    HANDLE journal, Journal& state, bool fresh,
    const std::function<bool(HANDLE, std::wstring_view, std::wstring_view)>& readonly_intent) {
  const auto mark = [&migration](const char* phase) { if (migration.diagnostic_stage) *migration.diagnostic_stage = phase; };
  const auto check_root = [&] {
    mark("data.private-migration.source-identity");
    const auto id = Id(source);
    if (fresh) state.source = id;
    else if (!Same(state.source, id)) {
      mark("data.private-migration.source-root-mismatch");
      throw Failure{ERROR_RETRY};
    }
  };
  check_root();
  mark("data.private-migration.source-inventory");
  auto nodes = Inventory(source, {}, true, readonly_intent, fresh ? SourceAuthorization(migration) : nullptr);
  mark("data.private-migration.source-digest");
  const auto inventory = InventoryDigest(nodes, true, migration.diagnostic_stage);
  check_root();
  if (fresh) {
    mark("data.private-migration.source-journal-write");
    state.inventory = inventory;
    Save(journal, state);
  } else if (state.inventory != inventory) {
    mark("data.private-migration.source-inventory-mismatch");
    throw Failure{ERROR_RETRY};
  }
  return nodes;
}
} // namespace

DWORD MigratePrivateData(const PrivateDataMigration& migration) try {
  const auto mark = [&migration](const char* phase) { if (migration.diagnostic_stage) *migration.diagnostic_stage = phase; };
  mark("data.private-migration.tokens");
  Need(migration.desktop_token && migration.private_token, ERROR_INVALID_PARAMETER);
  const auto desktop = User(migration.desktop_token), private_user = User(migration.private_token);
  const PSID private_sid = reinterpret_cast<const TOKEN_USER*>(private_user.data())->User.Sid;
  Need(!EqualSid(reinterpret_cast<const TOKEN_USER*>(desktop.data())->User.Sid, private_sid), ERROR_ACCESS_DENIED);
  mark("data.private-migration.paths");
  const auto source_path = Full(migration.source_data), target_path = Full(migration.target_data);
  Need(!Under(source_path, target_path) && !Under(target_path, source_path), ERROR_INVALID_NAME);
  mark("data.private-migration.security-descriptor");
  Security security(private_sid, migration.system_server_sid);
  mark("data.private-migration.journal-root");
  Chain journal_root(Full(migration.journal_directory), FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES);
  security.Verify(journal_root.get());
  mark("data.private-migration.binding");
  Digest binding; binding.Add(source_path.c_str(), (source_path.size() + 1) * 2); binding.Add(target_path.c_str(), (target_path.size() + 1) * 2);
  const auto digest = binding.Finish(); const auto suffix = Hex(digest.data(), 16);
  const auto name = L"data-migration-" + Hex(digest.data(), digest.size()) + L".journal";
  mark("data.private-migration.journal-open");
  Handle journal; bool fresh = false;
  try { journal.value = Open(journal_root.get(), name, GENERIC_READ | GENERIC_WRITE | READ_CONTROL, FILE_OPEN, false, 0); }
  catch (const Failure& failure) { if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw; fresh = true; }
  Journal state;
  if (!fresh) {
    Info(journal.value, false); security.Verify(journal.value); const auto raw = ReadSmall(journal.value);
    if (raw.empty()) fresh = true; // Interrupted before the first durable phase.
    else {
      Need(raw.size() == sizeof(state)); std::memcpy(&state, raw.data(), sizeof(state));
      Need(state.magic == 0x314d4447 && state.phase >= 1 && state.phase <= 4 &&
          ((state.version == 2 && state.reserved == 0) ||
           (state.version == 3 && state.reserved == 1 && (state.phase == 1 || state.phase == 4))));
    }
  }
  mark("data.private-migration.target-parent");
  const size_t slash = target_path.rfind(L'\\'); Need(slash > 2, ERROR_INVALID_NAME);
  Chain target_parent(target_path.substr(0, slash), FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL);
  security.Verify(target_parent.get());
  if (!fresh && state.phase == 4) {
    Handle target(Open(target_parent.get(), target_path.substr(slash + 1), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY | FILE_READ_EA | READ_CONTROL, FILE_OPEN, true));
    security.Verify(target.value); Need(Same(state.target, Id(target.value)), ERROR_NOT_SAME_OBJECT); return ERROR_SUCCESS;
  }
  const auto initialize_empty = [&] {
    // The first absence decision is durable before creating the target. A
    // later desktop-only metadata directory must never be imported over a
    // private device which has already admitted applications.
    mark("data.private-migration.empty-intent");
    if (fresh) {
      try {
        Handle target(Open(target_parent.get(), target_path.substr(slash + 1), FILE_READ_ATTRIBUTES, FILE_OPEN, true));
        throw Failure{ERROR_ALREADY_EXISTS};
      } catch (const Failure& failure) {
        if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw;
      }
      if (journal.value == INVALID_HANDLE_VALUE)
        journal.value = Open(journal_root.get(), name, GENERIC_READ | GENERIC_WRITE | READ_CONTROL,
            FILE_CREATE, false, 0, security.sd.value);
      Info(journal.value, false); security.Verify(journal.value);
      state.version = 3; state.reserved = 1; Save(journal.value, state);
    }
    mark("data.private-migration.empty-target");
    Handle target(Open(target_parent.get(), target_path.substr(slash + 1),
        FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY | FILE_READ_EA | READ_CONTROL,
        FILE_OPEN_IF, true, FILE_SHARE_READ, security.sd.value));
    security.Verify(target.value);
    // Recovery from an interrupted intent accepts only the still-empty,
    // protected directory. Existing data without a completed receipt stays
    // ambiguous and fails closed; it is never silently adopted or replaced.
    Need(Children(target.value).empty() && Eas(target.value).empty() && Streams(target.value).empty(), ERROR_DIR_NOT_EMPTY);
    state.target = Id(target.value); state.phase = 4;
    mark("data.private-migration.empty-commit");
    Save(journal.value, state);
  };
  if (!fresh && state.version == 3) { initialize_empty(); return ERROR_SUCCESS; }
  mark("data.private-migration.source-root");
  std::unique_ptr<Chain> source;
  try { source = std::make_unique<Chain>(source_path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA | READ_CONTROL | WRITE_DAC | WRITE_OWNER | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | DELETE); }
  catch (const Failure& failure) {
    if (failure.code != ERROR_PATH_NOT_FOUND && failure.code != ERROR_FILE_NOT_FOUND) throw;
    if (fresh) { initialize_empty(); return ERROR_SUCCESS; }
    Need(state.phase == 4, ERROR_PATH_NOT_FOUND);
  }
  Need(source != nullptr, ERROR_PATH_NOT_FOUND);
  Need(migration.elevated_consent, ERROR_ELEVATION_REQUIRED);
  mark("data.private-migration.source-authorization");
  if (fresh) {
    AuthorizeSource(*source, source_path, SourceAuthorization(migration), migration.source_parent_private);
    try { Handle target(Open(target_parent.get(), target_path.substr(slash + 1), FILE_READ_ATTRIBUTES, FILE_OPEN, true)); throw Failure{ERROR_ALREADY_EXISTS}; }
    catch (const Failure& failure) { if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw; }
  }
  mark("data.private-migration.stop-legacy");
  Need(bool(migration.stop_legacy), ERROR_INVALID_PARAMETER); const auto stopped = migration.stop_legacy(); Need(stopped == ERROR_SUCCESS, stopped);
  mark("data.private-migration.journal-create");
  if (journal.value == INVALID_HANDLE_VALUE) journal.value = Open(journal_root.get(), name, GENERIC_READ | GENERIC_WRITE | READ_CONTROL, FILE_CREATE, false, 0, security.sd.value);
  security.Verify(journal.value);
  const auto recovery_name = L"migration-originals-" + suffix, manifest_name = L"migration-identities-" + suffix;
  mark("data.private-migration.recovery-directory");
  Handle recovery(Open(journal_root.get(), recovery_name, FILE_ALL_ACCESS, fresh || state.phase == 1 ? FILE_OPEN_IF : FILE_OPEN,
      true, FILE_SHARE_READ | FILE_SHARE_WRITE, security.sd.value)); security.Verify(recovery.value);
  mark("data.private-migration.manifest-open");
  Handle manifest(Open(journal_root.get(), manifest_name, GENERIC_READ | GENERIC_WRITE | READ_CONTROL,
      fresh || state.phase == 1 ? FILE_OPEN_IF : FILE_OPEN, false, 0, security.sd.value)); security.Verify(manifest.value);
  mark("data.private-migration.readonly-journal");
  Handle readonly_file(Open(journal_root.get(), L"migration-readonly-" + suffix, GENERIC_READ | GENERIC_WRITE | READ_CONTROL, FILE_OPEN_IF, false, 0, security.sd.value)); security.Verify(readonly_file.value);
  const auto readonly_raw = ReadSmall(readonly_file.value);
  auto readonly_records = readonly_raw.empty() ? std::vector<Original>{} : ReadManifest(readonly_raw);
  auto readonly_intent = [&](HANDLE parent, std::wstring_view leaf, std::wstring_view relative) {
    Handle metadata(Open(parent, leaf, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, FILE_OPEN, false, 0));
    const auto id = Id(metadata.value); FILE_BASIC_INFO basic{}; Win(GetFileInformationByHandleEx(metadata.value, FileBasicInfo, &basic, sizeof(basic)));
    auto record = std::find_if(readonly_records.begin(), readonly_records.end(), [&](const Original& original) { return original.relative == relative; });
    if (record != readonly_records.end()) Need(Same(record->id, id), ERROR_NOT_SAME_OBJECT);
    if ((basic.FileAttributes & FILE_ATTRIBUTE_READONLY) && record == readonly_records.end()) {
      // Flush intent before changing legacy metadata, so a power loss cannot
      // silently discard the source read-only attribute from the private copy.
      if (readonly_records.empty()) readonly_records.push_back({L"", state.source, true});
      readonly_records.push_back({std::wstring(relative), id, false}); std::vector<Node> records;
      for (const auto& original : readonly_records) { Node node; node.relative = original.relative; node.id = original.id; node.directory = original.directory; records.push_back(std::move(node)); }
      Write(readonly_file.value, Manifest(records));
      ClearReadOnly(metadata.value); return true;
    }
    if (basic.FileAttributes & FILE_ATTRIBUTE_READONLY) ClearReadOnly(metadata.value);
    return record != readonly_records.end();
  };
  if (fresh || state.phase == 1) {
    auto nodes = InventoryMigrationSource(migration, source->get(), journal.value, state, fresh, readonly_intent);
    mark("data.private-migration.source-seal");
    for (const auto& node : nodes) { security.Seal(node.file.value); security.Verify(node.file.value); }
    CopyTree(nodes, recovery.value, security, migration, false);
    mark("data.private-migration.manifest-write");
    Write(manifest.value, Manifest(nodes));
    mark("data.private-migration.recovery-inventory");
    auto saved = Inventory(recovery.value); Need(InventoryDigest(nodes, false) == InventoryDigest(saved, false), ERROR_CRC);
    Need(InventoryDigest(nodes) == state.inventory, ERROR_RETRY);
    mark("data.private-migration.recovery-journal");
    state.recovery = Id(recovery.value); state.content = InventoryDigest(saved, false); state.manifest = HashFile(manifest.value); state.phase = 2; Save(journal.value, state);
  }
  mark("data.private-migration.recovery-verify");
  Need(Same(state.source, Id(source->get())) && Same(state.recovery, Id(recovery.value)), ERROR_NOT_SAME_OBJECT);
  Need(HashFile(manifest.value) == state.manifest, ERROR_CRC);
  const auto originals = ReadManifest(ReadSmall(manifest.value));
  auto saved = Inventory(recovery.value); Need(InventoryDigest(saved, false) == state.content, ERROR_CRC);
  if (state.phase == 2) {
    mark("data.private-migration.target-stage");
    const auto stage_name = L"migration-" + suffix;
    Handle stage;
    bool published = false;
    try { stage.value = Open(target_parent.get(), target_path.substr(slash + 1), FILE_ALL_ACCESS, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE); published = true; }
    catch (const Failure& failure) { if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw; }
    // A crash after atomic rename but before phase3 is recovered by recopying
    // from the authenticated private archive and verifying every byte again.
    if (!published) stage.value = Open(target_parent.get(), stage_name, FILE_ALL_ACCESS, FILE_OPEN_IF, true, FILE_SHARE_READ | FILE_SHARE_WRITE, security.sd.value);
    security.Verify(stage.value);
    CopyTree(saved, stage.value, security, migration, true);
    mark("data.private-migration.target-publish");
    if (!published) Rename(stage.value, target_parent.get(), target_path.substr(slash + 1));
    state.target = Id(stage.value); state.phase = 3; Save(journal.value, state);
  }
  mark("data.private-migration.target-verify");
  Handle target(Open(target_parent.get(), target_path.substr(slash + 1), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY | FILE_READ_EA | READ_CONTROL, FILE_OPEN, true));
  security.Verify(target.value); Need(Same(state.target, Id(target.value)), ERROR_NOT_SAME_OBJECT);
  // Phase3 recovery also revalidates the published generation before any
  // irreversible retirement. The raw private archive stays intact throughout.
  auto published = Inventory(target.value);
  Need(published.size() == saved.size(), ERROR_CRC);
  for (size_t i = 0; i < saved.size(); ++i) {
    const auto& before = saved[i]; const auto& after = published[i];
    Need(before.relative == after.relative && before.directory == after.directory && before.fifo == after.fifo && Eas(before.file.value) == Eas(after.file.value), ERROR_CRC);
    if (!before.directory) {
      if (!before.fifo && Encrypted(before.file.value, before.relative)) {
        Secret first, second; Unprotect(SourceCrypto(migration), ReadSmall(before.file.value), &first); Unprotect(TargetCrypto(migration), ReadSmall(after.file.value), &second);
        Need(first.blob.cbData == second.blob.cbData && !std::memcmp(first.blob.pbData, second.blob.pbData, first.blob.cbData), ERROR_CRC);
      } else Need(HashFile(before.file.value) == HashFile(after.file.value), ERROR_CRC);
      Need(before.streams.size() == after.streams.size(), ERROR_CRC);
      for (size_t n = 0; n < before.streams.size(); ++n) Need(before.streams[n].name == after.streams[n].name && HashFile(before.streams[n].file.value) == HashFile(after.streams[n].file.value), ERROR_CRC);
    }
  }
  mark("data.private-migration.source-retire");
  auto remaining = Inventory(source->get(), [&](std::wstring_view relative) {
    return std::any_of(originals.begin(), originals.end(), [&](const Original& original) { return !original.directory && original.relative == relative; });
  }, true, readonly_intent); Retire(&remaining, originals, saved);
  mark("data.private-migration.complete-journal");
  state.phase = 4; Save(journal.value, state); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; }
  catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
  catch (...) { return ERROR_GEN_FAILURE; }

namespace {
struct PackageState {
  uint32_t magic = 0x31545047, version = 1, pending = 0, desktop = 0, target_desktop = 0, empty = 0;
  uint64_t generation = 0;
  FILE_ID_INFO original[2]{}, published[2]{};
  uint32_t step[2]{};
};
void PackageSave(HANDLE file, const PackageState& state) { Write(file, {reinterpret_cast<const BYTE*>(&state), sizeof(state)}); }
struct PackageTransaction {
  const PrivatePackageTransition& spec;
  std::vector<BYTE> private_user;
  Security security;
  std::wstring data, suffix;
  Chain journal_root;
  Handle journal;
  PackageState state;
  bool exists = false;
  explicit PackageTransaction(const PrivatePackageTransition& input, bool create)
      : spec(input), private_user(User(input.private_token)),
        security(reinterpret_cast<const TOKEN_USER*>(private_user.data())->User.Sid, input.system_server_sid),
        data(Full(input.data_root)),
        journal_root(Full(input.journal_directory), FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES) {
    Need(input.private_token && input.desktop_token && !input.package.empty() && input.package.size() <= 255, ERROR_INVALID_PARAMETER);
    Need(input.package.front() != L'.' && input.package.back() != L'.' &&
        std::all_of(input.package.begin(), input.package.end(), [](wchar_t c) { return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'_' || c == L'.'; }), ERROR_INVALID_NAME);
    Need(runtime_wire::ValidInstallationOwner(std::wstring_view(input.owner)), ERROR_INVALID_PARAMETER);
    security.Verify(journal_root.get());
    Digest binding; binding.Add(data.c_str(), (data.size() + 1) * 2); binding.Add(input.package.c_str(), (input.package.size() + 1) * 2); binding.Add(input.owner.c_str(), (input.owner.size() + 1) * 2);
    const auto hash = binding.Finish(); suffix = Hex(hash.data(), 16);
    const auto name = L"package-identity-" + suffix + L".journal";
    try { journal.value = Open(journal_root.get(), name, GENERIC_READ | GENERIC_WRITE | READ_CONTROL, FILE_OPEN, false, 0); exists = true; }
    catch (const Failure& failure) {
      if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw;
      if (create) { journal.value = Open(journal_root.get(), name, GENERIC_READ | GENERIC_WRITE | READ_CONTROL, FILE_CREATE, false, 0, security.sd.value); exists = true; }
    }
    if (exists) {
      Info(journal.value, false); security.Verify(journal.value); const auto bytes = ReadSmall(journal.value);
      if (!bytes.empty()) { Need(bytes.size() == sizeof(state)); std::memcpy(&state, bytes.data(), sizeof(state)); }
      Need(state.magic == 0x31545047 && state.version == 1 && state.pending <= 1 && state.desktop <= 1 && state.target_desktop <= 1 && state.empty <= 3 && state.generation <= 1000000 && state.step[0] <= 3 && state.step[1] <= 3);
    }
  }
  std::wstring ParentPath(size_t index) const { return data + (index ? L"\\user_de\\0" : L"\\data"); }
  std::wstring NewLeaf() const { return spec.package + L".gesher-new-" + suffix + L"-" + std::to_wstring(state.generation); }
  std::wstring OldLeaf() const { return spec.package + L".gesher-old-" + suffix + L"-" + std::to_wstring(state.generation); }
  Handle Directory(HANDLE parent, const std::wstring& leaf, bool create = false) const {
    Handle result(Open(parent, leaf, FILE_ALL_ACCESS, create ? FILE_OPEN_IF : FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE, security.sd.value));
    Info(result.value, true); return result;
  }
  void VerifyPublished() const {
    for (size_t i = 0; i < 2; ++i) {
      Need(state.step[i] == 3); Chain parent(ParentPath(i), FILE_LIST_DIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES); security.Verify(parent.get());
      // An immutable portable snapshot already pins this directory against
      // deletion. Verification needs only its identity and owner, not DELETE.
      Handle directory(Open(parent.get(), spec.package, FILE_READ_ATTRIBUTES | READ_CONTROL,
          FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE));
      Info(directory.value, true); Need(Same(Id(directory.value), state.published[i]), ERROR_NOT_SAME_OBJECT);
      // The backend may already have applied the explicitly approved desktop
      // ACL. Object identity and SYSTEM ownership must still match the journal.
      Local descriptor; PSID owner = nullptr; const auto status = GetSecurityInfo(directory.value, SE_FILE_OBJECT,
          OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value));
      Need(status == ERROR_SUCCESS, status); Need(owner && IsWellKnownSid(owner, WinLocalSystemSid), ERROR_ACCESS_DENIED);
    }
  }
};
} // namespace
DWORD QueryPrivatePackageTransition(const PrivatePackageTransition& spec, PrivatePackageMode* mode) try {
  Need(mode != nullptr, ERROR_INVALID_PARAMETER); PackageTransaction transaction(spec, false);
  *mode = transaction.state.pending ? (transaction.state.target_desktop ? PrivatePackageMode::kPendingDesktop : PrivatePackageMode::kPendingPrivate)
      : (transaction.state.desktop ? PrivatePackageMode::kDesktop : PrivatePackageMode::kPrivate);
  if (transaction.exists && transaction.state.generation && !transaction.state.pending) transaction.VerifyPublished();
  return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }

DWORD PreparePrivatePackageTransition(const PrivatePackageTransition& spec) try {
  const auto mark = [&spec](const char* phase) { if (spec.diagnostic_stage) *spec.diagnostic_stage = phase; };
  mark("isolation.transaction-open");
  PackageTransaction transaction(spec, true); auto& state = transaction.state;
  Need(bool(spec.stop_installation), ERROR_INVALID_PARAMETER);
  mark("isolation.stop-installation");
  const DWORD stopped = spec.stop_installation(); Need(stopped == ERROR_SUCCESS, stopped);
  mark("isolation.prepare-state");
  if (!state.pending && state.desktop == uint32_t(spec.to_desktop)) { if (state.generation) transaction.VerifyPublished(); return ERROR_SUCCESS; }
  if (state.pending) Need(state.target_desktop == uint32_t(spec.to_desktop), ERROR_BUSY);
  else {
    Need(state.generation < 1000000, ERROR_NOT_ENOUGH_QUOTA);
    ++state.generation; state.pending = 1; state.target_desktop = spec.to_desktop; state.empty = 0;
    for (size_t i = 0; i < 2; ++i) {
      mark(i ? "isolation.de-parent-open" : "isolation.ce-parent-open");
      Chain parent(transaction.ParentPath(i), FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES);
      mark(i ? "isolation.de-parent-security" : "isolation.ce-parent-security");
      transaction.security.Verify(parent.get()); Handle source;
      mark(i ? "isolation.de-source-open" : "isolation.ce-source-open");
      try { source = transaction.Directory(parent.get(), spec.package); }
      catch (const Failure& failure) { if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw; state.empty |= 1u << i; }
      state.original[i] = source.value == INVALID_HANDLE_VALUE ? FILE_ID_INFO{} : Id(source.value); state.published[i] = {}; state.step[i] = 0;
    }
    PackageSave(transaction.journal.value, state);
  }
  for (size_t i = 0; i < 2; ++i) {
    const auto parent_path = transaction.ParentPath(i);
    mark(i ? "isolation.de-parent-reopen" : "isolation.ce-parent-reopen");
    Chain parent(parent_path, FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES); transaction.security.Verify(parent.get());
    if (state.step[i] == 0) {
      if ((state.empty & (1u << i)) && Same(state.original[i], FILE_ID_INFO{})) {
        auto empty = transaction.Directory(parent.get(), spec.package, true); transaction.security.Verify(empty.value);
        Need(Children(empty.value).empty(), ERROR_RETRY); state.original[i] = Id(empty.value); PackageSave(transaction.journal.value, state);
      }
      auto source = transaction.Directory(parent.get(), spec.package); Need(Same(Id(source.value), state.original[i]), ERROR_NOT_SAME_OBJECT); source.close();
      PrivateDataMigration migration;
      migration.source_data = parent_path + L"\\" + spec.package;
      migration.target_data = parent_path + L"\\" + transaction.NewLeaf();
      migration.journal_directory = spec.journal_directory; migration.private_token = spec.private_token; migration.desktop_token = spec.desktop_token;
      migration.crypto_source_token = state.desktop ? spec.desktop_token : spec.private_token;
      migration.crypto_target_token = spec.to_desktop ? spec.desktop_token : spec.private_token;
      // Desktop-owned data is authorized as the desktop user, who is deliberately
      // not allowed into the private parent verified above: prove access to the
      // package directory itself, not to the path that leads to it.
      const bool desktop_source = state.desktop && !(state.empty & (1u << i));
      migration.source_authorization_token = desktop_source ? spec.desktop_token : spec.private_token;
      migration.source_parent_private = desktop_source;
      migration.system_server_sid = spec.system_server_sid; migration.elevated_consent = true; migration.stop_legacy = spec.stop_installation;
      migration.diagnostic_stage = spec.diagnostic_stage;
      const DWORD status = MigratePrivateData(migration); Need(status == ERROR_SUCCESS, status);
      mark(i ? "isolation.de-target-identity" : "isolation.ce-target-identity");
      auto target = transaction.Directory(parent.get(), transaction.NewLeaf()); transaction.security.Verify(target.value);
      state.published[i] = Id(target.value); state.step[i] = 1; PackageSave(transaction.journal.value, state);
    }
    if (state.step[i] == 1) {
      mark(i ? "isolation.de-retire-name" : "isolation.ce-retire-name");
      Handle old;
      try { old = transaction.Directory(parent.get(), spec.package); }
      catch (const Failure& failure) { if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw; }
      if (old.value != INVALID_HANDLE_VALUE) { Need(Same(Id(old.value), state.original[i]), ERROR_NOT_SAME_OBJECT); Rename(old.value, parent.get(), transaction.OldLeaf()); }
      else { auto retired = transaction.Directory(parent.get(), transaction.OldLeaf()); Need(Same(Id(retired.value), state.original[i]), ERROR_NOT_SAME_OBJECT); }
      state.step[i] = 2; PackageSave(transaction.journal.value, state);
    }
    if (state.step[i] == 2) {
      mark(i ? "isolation.de-publish-name" : "isolation.ce-publish-name");
      Handle current;
      try { current = transaction.Directory(parent.get(), spec.package); }
      catch (const Failure& failure) { if (failure.code != ERROR_FILE_NOT_FOUND && failure.code != ERROR_PATH_NOT_FOUND) throw; }
      if (current.value != INVALID_HANDLE_VALUE) Need(Same(Id(current.value), state.published[i]), ERROR_NOT_SAME_OBJECT);
      else { auto fresh = transaction.Directory(parent.get(), transaction.NewLeaf()); transaction.security.Verify(fresh.value); Need(Same(Id(fresh.value), state.published[i]), ERROR_NOT_SAME_OBJECT); Rename(fresh.value, parent.get(), spec.package); }
      state.step[i] = 3; PackageSave(transaction.journal.value, state);
    }
  }
  mark("isolation.verify-published");
  transaction.VerifyPublished(); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }

DWORD CommitPrivatePackageTransition(const PrivatePackageTransition& spec) try {
  PackageTransaction transaction(spec, false); auto& state = transaction.state;
  if (!transaction.exists) return spec.to_desktop ? ERROR_NOT_READY : ERROR_SUCCESS;
  if (!state.pending) { Need(state.desktop == uint32_t(spec.to_desktop), ERROR_INVALID_STATE); if (state.generation) transaction.VerifyPublished(); return ERROR_SUCCESS; }
  Need(state.target_desktop == uint32_t(spec.to_desktop), ERROR_INVALID_STATE); transaction.VerifyPublished();
  state.desktop = state.target_desktop; state.pending = 0; PackageSave(transaction.journal.value, state); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }


DWORD RefreshPrivatePackageTransition(const PrivatePackageTransition& spec, bool& deferred) try {
  PackageTransaction transaction(spec, false); auto& state = transaction.state;
  deferred = state.pending != 0;
  if (deferred) return ERROR_SUCCESS;
  if (!transaction.exists || !state.generation) return ERROR_SUCCESS;
  Need(bool(spec.stop_installation), ERROR_INVALID_PARAMETER);
  const DWORD stopped = spec.stop_installation(); Need(stopped == ERROR_SUCCESS, stopped);
  for (size_t i = 0; i < 2; ++i) {
    Chain parent(transaction.ParentPath(i), FILE_LIST_DIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES);
    transaction.security.Verify(parent.get()); auto current = transaction.Directory(parent.get(), spec.package);
    if (Same(Id(current.value), state.published[i])) continue;
    // Only a trusted maintenance barrier may adopt fresh roots. The canonical
    // parent remains private and every new object must have only the trusted
    // realm ACL, never a desktop/application/Everyone grant.
    auto nodes = Inventory(current.value);
    for (const auto& node : nodes) transaction.security.Verify(node.file.value, true);
    for (const auto& node : nodes) transaction.security.Seal(node.file.value);
    state.published[i] = Id(current.value);
  }
  PackageSave(transaction.journal.value, state); transaction.VerifyPublished(); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }


namespace private_assets {
namespace { struct Tree { std::unique_ptr<Chain> ancestors; std::vector<Node> nodes; Omit omit; }; }
DWORD Pin(const std::wstring& path, const Omit& omit, Snapshot* result) try {
  Need(result && !result->owner && result->entries.empty(), ERROR_INVALID_PARAMETER);
  auto tree = std::make_shared<Tree>(); const auto full = Full(path);
  tree->ancestors = std::make_unique<Chain>(full, GENERIC_READ);
  tree->nodes = Inventory(tree->ancestors->get(), {}, false, {}, nullptr, true, omit); tree->omit = omit;
  Need(tree->nodes.size() <= 20000, ERROR_NOT_ENOUGH_QUOTA); uint64_t total = 0;
  for (const auto& node : tree->nodes) {
    if (!node.directory) { total += Size(node.file.value); for (const auto& stream : node.streams) total += Size(stream.file.value); Need(total <= (8ULL << 30), ERROR_FILE_TOO_LARGE); }
    result->entries.push_back({node.relative, node.file.value, node.directory});
  }
  result->path = full; result->owner = std::move(tree); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
DWORD Hash(const Snapshot& source, bool identity, std::array<BYTE,32>* result) try {
  Need(source.owner && result, ERROR_INVALID_PARAMETER); const auto tree = std::static_pointer_cast<Tree>(source.owner);
  std::vector<std::vector<std::wstring>> expected(tree->nodes.size());
  for (size_t i = 1; i < tree->nodes.size(); ++i) expected[tree->nodes[i].parent].push_back(tree->nodes[i].leaf);
  for (size_t i = 0; i < tree->nodes.size(); ++i) if (tree->nodes[i].directory) {
    auto names = Children(tree->nodes[i].file.value);
    if (tree->omit) std::erase_if(names, [&](const std::wstring& leaf) { return tree->omit(tree->nodes[i].relative.empty() ? leaf : tree->nodes[i].relative + L"\\" + leaf); });
    Need(names == expected[i], ERROR_RETRY);
  }
  const auto content = InventoryDigest(tree->nodes, identity); Digest hash; hash.Add(content.data(), content.size());
  if (identity) for (const auto& node : tree->nodes) {
    FILE_BASIC_INFO basic{}; Win(GetFileInformationByHandleEx(node.file.value, FileBasicInfo, &basic, sizeof(basic)));
    if (!node.directory) hash.Add(&basic.LastWriteTime, sizeof(basic.LastWriteTime)); hash.Add(&basic.FileAttributes, sizeof(basic.FileAttributes));
    if (!node.directory) { const auto bytes = Size(node.file.value); hash.Add(&bytes, sizeof(bytes)); }
  }
  *result = hash.Finish(); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
DWORD Directory(const std::wstring& path, PSID private_sid, PSID parent_server_sid, std::shared_ptr<void>* pin,
                const char** startup_stage) try {
  const auto mark = [startup_stage](const char* name) { if (startup_stage) *startup_stage = name; };
  mark("data.private-system-view.parent-directory.arguments");
  Need(private_sid && IsValidSid(private_sid) && pin && !*pin, ERROR_INVALID_PARAMETER);
  const auto full = Full(path); const auto slash = full.rfind(L'\\'); Need(slash > 2, ERROR_INVALID_NAME);
  auto tree = std::make_shared<Tree>();
  mark("data.private-system-view.parent-directory.open-parent");
  tree->ancestors = std::make_unique<Chain>(full.substr(0, slash), FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES);
  mark("data.private-system-view.parent-directory.parent-security-descriptor");
  Security parent_security(private_sid, parent_server_sid); parent_security.Verify(tree->ancestors->get(), false, startup_stage, true);
  mark("data.private-system-view.parent-directory.child-security-descriptor");
  Security security(private_sid);
  mark("data.private-system-view.parent-directory.create-child");
  // This opaque lifetime pin is only inspected and closed. Do not request
  // unused DELETE access, which conflicts with later Copy/Pin reopens. Its
  // own sharing mode still excludes every deletion or rename of this object.
  Handle root(Open(tree->ancestors->get(), full.substr(slash + 1), FILE_ALL_ACCESS & ~DELETE, FILE_OPEN_IF, true, FILE_SHARE_READ | FILE_SHARE_WRITE, security.sd.value));
  mark("data.private-system-view.parent-directory.child-type");
  Info(root.value, true); security.Verify(root.value, false, startup_stage);
  tree->ancestors->pins.push_back(std::move(root)); *pin = std::move(tree); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
DWORD Copy(const Snapshot& source, const std::wstring& destination, PSID private_sid, const Omit& omit) try {
  Need(source.owner && private_sid && IsValidSid(private_sid), ERROR_INVALID_PARAMETER);
  const auto full = Full(destination); const auto slash = full.rfind(L'\\'); Need(slash > 2, ERROR_INVALID_NAME);
  Chain parent(full.substr(0, slash), FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES);
  Security security(private_sid); security.Verify(parent.get());
  Handle root(Open(parent.get(), full.substr(slash + 1), FILE_ALL_ACCESS, FILE_OPEN_IF, true, FILE_SHARE_READ | FILE_SHARE_WRITE, security.sd.value)); security.Verify(root.value);
  const auto tree = std::static_pointer_cast<Tree>(source.owner); PrivateDataMigration unused;
  CopyTree(tree->nodes, root.value, security, unused, false, omit); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
} // namespace private_assets

namespace {
void ArchiveNumber(std::vector<BYTE>& bytes, uint64_t value, size_t width) {
  for (size_t i = 0; i != width; ++i) bytes.push_back(static_cast<BYTE>(value >> (i * 8)));
}
// The only plaintext key representation lives in Secret's scrubbed DPAPI
// allocation while its bytes enter the authenticated cipher callback. No
// temporary plaintext archive is created, including on a removable volume.
constexpr DWORD kPortableAttributes = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
    FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;
class PortableTreeSource {
 public:
  PortableTreeSource(std::vector<Node> nodes, HANDLE token,
      std::function<DWORD(std::wstring_view, HANDLE*)> key_identity = {})
      : nodes_(std::move(nodes)), token_(token), key_identity_(std::move(key_identity)) {
    Need(!nodes_.empty() && nodes_.size() <= 100000);
    names_.resize(nodes_.size());
    for (size_t i = 1; i < nodes_.size(); ++i) names_[nodes_[i].parent].push_back(nodes_[i].leaf);
    for (auto& names : names_) std::sort(names.begin(), names.end());
    const char magic[] = "GSHRDT01";
    literal_.assign(magic, magic + 8); ArchiveNumber(literal_, nodes_.size(), 4); ArchiveNumber(literal_, 0, 4);
  }
  DWORD Read(std::span<std::byte> output, size_t* count) try {
    *count = 0;
    while (*count < output.size()) {
      if (literal_at_ != literal_.size()) {
        const auto length = std::min(output.size() - *count, literal_.size() - literal_at_);
        std::memcpy(output.data() + *count, literal_.data() + literal_at_, length);
        literal_at_ += length; *count += length; continue;
      }
      if (remaining_) {
        const DWORD length = static_cast<DWORD>(std::min<uint64_t>(output.size() - *count, remaining_));
        if (plaintext_) {
          const auto offset = plaintext_->blob.cbData - remaining_;
          std::memcpy(output.data() + *count, plaintext_->blob.pbData + offset, length);
        } else {
          DWORD read = 0; Win(ReadFile(payload_, output.data() + *count, length, &read, nullptr));
          Need(read == length, ERROR_HANDLE_EOF);
        }
        *count += length; remaining_ -= length; continue;
      }
      plaintext_.reset();
      literal_.clear(); literal_at_ = 0;
      if (active_ && stream_ != active_->streams.size()) {
        auto& stream = active_->streams[stream_++];
        Need(stream.name.size() <= 32768);
        ArchiveNumber(literal_, stream.name.size(), 4); remaining_ = Size(stream.file.value);
        ArchiveNumber(literal_, remaining_, 8);
        const auto* name = reinterpret_cast<const BYTE*>(stream.name.data());
        literal_.insert(literal_.end(), name, name + stream.name.size() * 2);
        payload_ = stream.file.value; Rewind(payload_); continue;
      }
      if (node_ != nodes_.size()) { Entry(); continue; }
      if (!ended_) {
        // Retained files refuse new writers and every name is pinned against
        // replacement. A directory can still gain a child; never seal a footer
        // which silently omits an entry created during the snapshot.
        for (size_t i = 0; i < nodes_.size(); ++i)
          if (nodes_[i].directory) Need(Children(nodes_[i].file.value) == names_[i], ERROR_RETRY);
        const char end[] = "GSHREND1"; literal_.assign(end, end + 8);
        ArchiveNumber(literal_, nodes_.size(), 4); ended_ = true; continue;
      }
      break;
    }
    return ERROR_SUCCESS;
  } catch (const Failure& failure) { return failure.code; }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
 private:
  void Entry() {
    active_ = &nodes_[node_++]; stream_ = 0;
    FILE_BASIC_INFO basic{}; Win(GetFileInformationByHandleEx(active_->file.value, FileBasicInfo, &basic, sizeof(basic)));
    Need(active_->leaf.size() <= 255 && active_->streams.size() <= 1024);
    Need(!(basic.FileAttributes & ~kPortableAttributes), ERROR_NOT_SUPPORTED);
    Need(active_->leaf.empty() || (active_->leaf.back() != L'.' && active_->leaf.back() != L' '), ERROR_NOT_SUPPORTED);
    const auto ea = Eas(active_->file.value); Need(ea.size() <= 65536);
    DWORD crypto = 0;
    remaining_ = active_->directory ? 0 : Size(active_->file.value);
    if (!active_->directory && Encrypted(active_->file.value, active_->relative)) {
      const auto record = ReadSmall(active_->file.value);
      crypto = !std::memcmp(record.data(), "GKP1", 4) ? 1 : 2;
      plaintext_ = std::make_unique<Secret>();
      try { Unprotect(token_, record, plaintext_.get()); }
      catch (const Failure& failure) {
        // Ordinary and newly migrated keys must prove private-user DPAPI as
        // before. A desktop-key exception is considered only after that proof
        // fails, and requires the authority's exact committed isolation owner.
        // Missing/invalid journals remain fatal; no data is published here.
        // Windows can also report NTE_BAD_KEY_STATE when this private token
        // cannot decrypt a key rewrapped to the approved desktop identity.
        if (crypto != 1 || !key_identity_ || (failure.code != ERROR_INVALID_DATA &&
            failure.code != static_cast<DWORD>(NTE_BAD_KEY_STATE))) throw;
        HANDLE source = nullptr;
        const DWORD status = key_identity_(active_->relative, &source); Need(status == ERROR_SUCCESS, status);
        Need(source != nullptr && source != INVALID_HANDLE_VALUE && source != token_, ERROR_ACCESS_DENIED);
        plaintext_ = std::make_unique<Secret>(); Unprotect(source, record, plaintext_.get());
      }
      Need(plaintext_->blob.cbData <= 16 * 1024 * 1024); remaining_ = plaintext_->blob.cbData;
    }
    std::vector<BYTE> metadata;
    ArchiveNumber(metadata, active_->parent, 4); ArchiveNumber(metadata, active_->directory ? 1 : 0, 4);
    ArchiveNumber(metadata, active_->leaf.size(), 4); ArchiveNumber(metadata, basic.FileAttributes, 4);
    for (const auto time : {basic.CreationTime, basic.LastAccessTime, basic.LastWriteTime, basic.ChangeTime})
      ArchiveNumber(metadata, static_cast<uint64_t>(time.QuadPart), 8);
    ArchiveNumber(metadata, remaining_, 8); ArchiveNumber(metadata, crypto, 4);
    ArchiveNumber(metadata, ea.size(), 4); ArchiveNumber(metadata, active_->streams.size(), 4);
    const auto* leaf = reinterpret_cast<const BYTE*>(active_->leaf.data());
    metadata.insert(metadata.end(), leaf, leaf + active_->leaf.size() * 2); metadata.insert(metadata.end(), ea.begin(), ea.end());
    ArchiveNumber(literal_, metadata.size(), 4); literal_.insert(literal_.end(), metadata.begin(), metadata.end());
    payload_ = active_->file.value; if (!active_->directory) Rewind(payload_);
  }
  std::vector<Node> nodes_;
  std::vector<std::vector<std::wstring>> names_;
  HANDLE token_, payload_ = INVALID_HANDLE_VALUE;
  std::function<DWORD(std::wstring_view, HANDLE*)> key_identity_;
  Node* active_ = nullptr;
  size_t node_ = 0, stream_ = 0, literal_at_ = 0;
  uint64_t remaining_ = 0;
  bool ended_ = false;
  std::vector<BYTE> literal_;
  std::unique_ptr<Secret> plaintext_;
};

uint64_t ArchiveValue(std::span<const BYTE> bytes, size_t at, size_t width) {
  Need(width <= 8 && at <= bytes.size() && width <= bytes.size() - at);
  uint64_t value = 0; for (size_t i = 0; i < width; ++i) value |= uint64_t(bytes[at + i]) << (8 * i);
  return value;
}
std::wstring ArchiveText(std::span<const BYTE> bytes) {
  Need(bytes.size() % 2 == 0); std::wstring text(bytes.size() / 2, 0);
  if (!bytes.empty()) std::memcpy(text.data(), bytes.data(), bytes.size());
  Need(text.find(L'\0') == text.npos, ERROR_INVALID_NAME); return text;
}
void AppendArchivePayload(HANDLE file, std::span<const BYTE> bytes) {
  while (!bytes.empty()) {
    DWORD written = 0; Win(WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr));
    Need(written && written <= bytes.size(), ERROR_WRITE_FAULT); bytes = bytes.subspan(written);
  }
}
// This sink never publishes a name outside the authority's new staging tree.
// Its caller must still verify the envelope's final tag and EOF before Finish.
class PortableTreeSink {
 public:
  PortableTreeSink(HANDLE root, HANDLE token, const Security& security)
      : root_(root), token_(token), security_(security) { Need(Children(root).empty() && Streams(root).empty()); }
  DWORD Feed(std::span<const std::byte> input) try {
    auto bytes = std::span<const BYTE>(reinterpret_cast<const BYTE*>(input.data()), input.size());
    while (!bytes.empty()) {
      Need(phase_ != Phase::kDone);
      if (phase_ == Phase::kPayload) {
        const size_t count = static_cast<size_t>(std::min<uint64_t>(bytes.size(), remaining_));
        Need(count != 0);
        if (secret_) std::memcpy(secret_->blob.pbData + payload_size_ - remaining_, bytes.data(), count);
        else AppendArchivePayload(output_, bytes.first(count));
        remaining_ -= count; bytes = bytes.subspan(count);
        if (!remaining_) EndPayload();
        continue;
      }
      const size_t count = std::min(needed_ - metadata_.size(), bytes.size());
      metadata_.insert(metadata_.end(), bytes.begin(), bytes.begin() + count); bytes = bytes.subspan(count);
      if (metadata_.size() == needed_) Advance();
    }
    return ERROR_SUCCESS;
  } catch (const Failure& failure) { return failure.code; }
    catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
  void Finish() {
    Need(phase_ == Phase::kDone && nodes_.size() == entries_);
    for (size_t i = nodes_.size(); i-- > 0;) {
      auto& node = nodes_[i];
      if (!node.directory) Win(FlushFileBuffers(node.file.value));
      Win(SetFileInformationByHandle(node.file.value, FileBasicInfo, &node.basic, sizeof(node.basic)));
      FILE_BASIC_INFO actual{};
      Win(GetFileInformationByHandleEx(node.file.value, FileBasicInfo, &actual, sizeof(actual)));
      Need(actual.FileAttributes == node.basic.FileAttributes, ERROR_NOT_SUPPORTED);
      Need(actual.CreationTime.QuadPart == node.basic.CreationTime.QuadPart &&
          actual.LastAccessTime.QuadPart == node.basic.LastAccessTime.QuadPart &&
          actual.LastWriteTime.QuadPart == node.basic.LastWriteTime.QuadPart &&
          actual.ChangeTime.QuadPart == node.basic.ChangeTime.QuadPart, ERROR_NOT_SUPPORTED);
      security_.Verify(node.file.value);
    }
  }
 private:
  enum class Phase { kHeader, kEntrySize, kEntry, kStreamHeader, kStreamName, kPayload, kFooter, kDone };
  struct Imported {
    Handle file;
    std::wstring leaf, relative;
    uint32_t parent = 0, depth = 0;
    bool directory = true;
    FILE_BASIC_INFO basic{};
  };
  void Next(Phase phase, size_t needed) { phase_ = phase; needed_ = needed; metadata_.clear(); }
  void BeginPayload(HANDLE file, uint64_t length, bool main) {
    Need(length <= (512ULL << 30) - total_, ERROR_FILE_TOO_LARGE); total_ += length;
    output_ = file; remaining_ = payload_size_ = length; main_ = main;
    Next(Phase::kPayload, 0);
    if (!length) EndPayload();
  }
  void EndPayload() {
    if (main_ && crypto_) {
      Need(secret_ != nullptr);
      std::vector<BYTE> record = crypto_ == 1 ? std::vector<BYTE>{'G','K','P','1'} : std::vector<BYTE>{'G','A','C','2'};
      const char* purpose = crypto_ == 1 ? "Gesher AndroidKeyStore GKP1" : "Gesher account store v1";
      DATA_BLOB entropy{static_cast<DWORD>(std::strlen(purpose)), reinterpret_cast<BYTE*>(const_cast<char*>(purpose))};
      Secret encrypted;
      Win(ImpersonateLoggedOnUser(token_));
      const BOOL ok = CryptProtectData(&secret_->blob, L"Gesher portable private data", &entropy,
          nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &encrypted.blob);
      const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
      if (!RevertToSelf()) std::abort(); Need(ok, error);
      Need(encrypted.blob.cbData <= 16 * 1024 * 1024 - 4, ERROR_FILE_TOO_LARGE);
      record.insert(record.end(), encrypted.blob.pbData, encrypted.blob.pbData + encrypted.blob.cbData);
      Secret verified; Unprotect(token_, record, &verified);
      Need(verified.blob.cbData == secret_->blob.cbData &&
          (!verified.blob.cbData || !std::memcmp(verified.blob.pbData, secret_->blob.pbData, verified.blob.cbData)), ERROR_CRC);
      Write(output_, record); secret_.reset();
    }
    if (!main_) { Win(FlushFileBuffers(stream_.value)); stream_.close(); }
    if (streams_remaining_) Next(Phase::kStreamHeader, 12);
    else Next(nodes_.size() == entries_ ? Phase::kFooter : Phase::kEntrySize, nodes_.size() == entries_ ? 12 : 4);
  }
  void Entry() {
    const std::span<const BYTE> data(metadata_);
    Imported node;
    node.parent = static_cast<uint32_t>(ArchiveValue(data, 0, 4));
    const auto kind = ArchiveValue(data, 4, 4), leaf_size = ArchiveValue(data, 8, 4);
    node.basic.FileAttributes = static_cast<DWORD>(ArchiveValue(data, 12, 4));
    Need(kind <= 1 && leaf_size <= 255 && !(node.basic.FileAttributes & ~kPortableAttributes), ERROR_NOT_SUPPORTED);
    node.directory = kind != 0;
    Need(bool(node.basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == node.directory);
    node.basic.CreationTime.QuadPart = static_cast<LONGLONG>(ArchiveValue(data, 16, 8));
    node.basic.LastAccessTime.QuadPart = static_cast<LONGLONG>(ArchiveValue(data, 24, 8));
    node.basic.LastWriteTime.QuadPart = static_cast<LONGLONG>(ArchiveValue(data, 32, 8));
    node.basic.ChangeTime.QuadPart = static_cast<LONGLONG>(ArchiveValue(data, 40, 8));
    const auto length = ArchiveValue(data, 48, 8), ea_size = ArchiveValue(data, 60, 4);
    crypto_ = static_cast<uint32_t>(ArchiveValue(data, 56, 4));
    streams_remaining_ = static_cast<uint32_t>(ArchiveValue(data, 64, 4));
    Need(crypto_ <= 2 && streams_remaining_ <= 1024 && ea_size <= 65536 &&
        metadata_.size() == 68 + leaf_size * 2 + ea_size);
    Need(streams_remaining_ <= 100000 - handles_, ERROR_BUFFER_OVERFLOW); handles_ += streams_remaining_;
    Need(!node.directory || (!length && !crypto_ && !streams_remaining_));
    Need(!crypto_ || length <= 16 * 1024 * 1024, ERROR_FILE_TOO_LARGE);
    node.leaf = ArchiveText(data.subspan(68, static_cast<size_t>(leaf_size * 2)));
    if (nodes_.empty()) {
      Need(node.parent == 0 && node.leaf.empty() && node.directory);
      HANDLE copy = nullptr; Win(DuplicateHandle(GetCurrentProcess(), root_, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS));
      node.file = Handle(copy);
    } else {
      Need(node.parent < nodes_.size() && nodes_[node.parent].directory && !node.leaf.empty() &&
          node.leaf != L"." && node.leaf != L".." && node.leaf.find_first_of(L"\\/:") == node.leaf.npos &&
          node.leaf.back() != L'.' && node.leaf.back() != L' ', ERROR_INVALID_NAME);
      node.depth = nodes_[node.parent].depth + 1; Need(node.depth <= 129, ERROR_BUFFER_OVERFLOW);
      node.relative = nodes_[node.parent].relative.empty() ? node.leaf : nodes_[node.parent].relative + L"\\" + node.leaf;
      // The retained no-delete sharing pins each created name. DELETE access
      // on the main file would prevent opening its ADS with the same no-delete
      // sharing, even though the stream belongs to this authenticated entry.
      node.file = Handle(Open(nodes_[node.parent].file.value, node.leaf, FILE_ALL_ACCESS & ~DELETE,
          FILE_CREATE, node.directory, FILE_SHARE_READ | FILE_SHARE_WRITE, security_.sd.value));
      Info(node.file.value, node.directory); security_.Verify(node.file.value);
    }
    Need(!crypto_ || CryptoName(node.relative));
    const auto ea = data.last(static_cast<size_t>(ea_size));
    if (!ea.empty()) {
      using Set = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);
      const auto set = reinterpret_cast<Set>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetEaFile"));
      Need(set != nullptr, ERROR_NOT_SUPPORTED); IO_STATUS_BLOCK io{};
      const auto status = set(node.file.value, &io, const_cast<BYTE*>(ea.data()), static_cast<ULONG>(ea.size()));
      Need(status >= 0, NativeError(status));
    }
    const auto saved_ea = Eas(node.file.value);
    Need(saved_ea.size() == ea.size() && std::equal(saved_ea.begin(), saved_ea.end(), ea.begin()), ERROR_CRC);
    nodes_.push_back(std::move(node));
    if (crypto_) {
      secret_ = std::make_unique<Secret>(); secret_->blob.cbData = static_cast<DWORD>(length);
      secret_->blob.pbData = static_cast<BYTE*>(LocalAlloc(LMEM_FIXED, static_cast<SIZE_T>(std::max<uint64_t>(length, 1))));
      Need(secret_->blob.pbData != nullptr, ERROR_NOT_ENOUGH_MEMORY);
    }
    BeginPayload(nodes_.back().file.value, length, true);
  }
  void Advance() {
    const std::span<const BYTE> data(metadata_);
    switch (phase_) {
      case Phase::kHeader:
        Need(!std::memcmp(data.data(), "GSHRDT01", 8) && ArchiveValue(data, 12, 4) == 0);
        entries_ = static_cast<uint32_t>(ArchiveValue(data, 8, 4)); Need(entries_ && entries_ <= 100000);
        nodes_.reserve(entries_); handles_ = entries_; Next(Phase::kEntrySize, 4); break;
      case Phase::kEntrySize: {
        const auto size = ArchiveValue(data, 0, 4); Need(size >= 68 && size <= 68 + 510 + 65536);
        Next(Phase::kEntry, static_cast<size_t>(size)); break;
      }
      case Phase::kEntry: Entry(); break;
      case Phase::kStreamHeader:
        stream_name_size_ = static_cast<uint32_t>(ArchiveValue(data, 0, 4)); stream_size_ = ArchiveValue(data, 4, 8);
        Need(streams_remaining_ && stream_name_size_ >= 8 && stream_name_size_ <= 32768);
        Next(Phase::kStreamName, stream_name_size_ * 2); break;
      case Phase::kStreamName: {
        const auto name = ArchiveText(data);
        Need(name.starts_with(L":") && name.ends_with(L":$DATA") && name != L"::$DATA" &&
            name.find_first_of(L"\\/") == name.npos && name.find(L':', 1) == name.size() - 6, ERROR_INVALID_NAME);
        auto& node = nodes_.back(); Need(!node.directory);
        stream_ = Handle(Open(nodes_[node.parent].file.value, node.leaf + name,
            GENERIC_READ | GENERIC_WRITE, FILE_CREATE, false, FILE_SHARE_READ | FILE_SHARE_WRITE));
        Info(stream_.value, false); --streams_remaining_; BeginPayload(stream_.value, stream_size_, false); break;
      }
      case Phase::kFooter:
        Need(!std::memcmp(data.data(), "GSHREND1", 8) && ArchiveValue(data, 8, 4) == entries_);
        Next(Phase::kDone, 0); break;
      default: throw Failure{ERROR_INVALID_DATA};
    }
  }
  HANDLE root_, token_, output_ = INVALID_HANDLE_VALUE;
  const Security& security_;
  Phase phase_ = Phase::kHeader;
  size_t needed_ = 16;
  std::vector<BYTE> metadata_;
  std::vector<Imported> nodes_;
  std::unique_ptr<Secret> secret_;
  Handle stream_;
  uint32_t entries_ = 0, crypto_ = 0, streams_remaining_ = 0, stream_name_size_ = 0, handles_ = 0;
  uint64_t remaining_ = 0, payload_size_ = 0, stream_size_ = 0, total_ = 0;
  bool main_ = false;
};
void DecodePortableTree(HANDLE input, const PortableDataKey& key, HANDLE token, const Security& security, HANDLE root,
    const std::function<bool()>& cancelled = {}) {
  PortableTreeSink sink(root, token, security);
  const DWORD status = DecryptPortableDataStream(input, key,
      [&](std::span<const std::byte> bytes) { return cancelled && cancelled() ? DWORD(ERROR_CANCELLED) : sink.Feed(bytes); });
  Need(status == ERROR_SUCCESS, status); sink.Finish();
}
}

DWORD WritePortablePrivateData(const std::wstring& source_data, HANDLE private_token, PSID system_server_sid,
    HANDLE encrypted_output, const PortableDataKey& key, const std::function<bool()>& cancelled,
    const std::function<DWORD(std::wstring_view, HANDLE*)>& key_identity) try {
  HANDLE raw = nullptr; Win(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)); Handle process_token(raw);
  const auto authority = User(raw);
  Need(IsWellKnownSid(reinterpret_cast<const TOKEN_USER*>(authority.data())->User.Sid, WinLocalSystemSid), ERROR_ACCESS_DENIED);
  const auto private_user = User(private_token);
  const PSID sid = reinterpret_cast<const TOKEN_USER*>(private_user.data())->User.Sid;
  Need(!IsWellKnownSid(sid, WinLocalSystemSid), ERROR_ACCESS_DENIED);
  Chain source(Full(source_data), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA | READ_CONTROL);
  Security security(sid, system_server_sid); security.Verify(source.get());
  PortableTreeSource stream(Inventory(source.get(), {}, false, {}, nullptr, true, {}, cancelled), private_token, key_identity);
  return EncryptPortableDataStream(encrypted_output, key,
      [&](std::span<std::byte> bytes, size_t* count) { return cancelled && cancelled() ? DWORD(ERROR_CANCELLED) : stream.Read(bytes, count); });
} catch (const Failure& failure) { return failure.code; }
  catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

DWORD ReadPortablePrivateData(HANDLE input, const PortableDataKey& key, HANDLE private_token,
    PSID system_server_sid, const std::wstring& staging_data) try {
  HANDLE raw = nullptr; Win(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)); Handle process_token(raw);
  const auto authority = User(raw);
  Need(IsWellKnownSid(reinterpret_cast<const TOKEN_USER*>(authority.data())->User.Sid, WinLocalSystemSid), ERROR_ACCESS_DENIED);
  const auto private_user = User(private_token);
  const PSID sid = reinterpret_cast<const TOKEN_USER*>(private_user.data())->User.Sid;
  Need(!IsWellKnownSid(sid, WinLocalSystemSid), ERROR_ACCESS_DENIED);
  Chain staging(Full(staging_data), FILE_ALL_ACCESS); Security security(sid, system_server_sid);
  security.Verify(staging.get()); DecodePortableTree(input, key, private_token, security, staging.get()); return ERROR_SUCCESS;
} catch (const Failure& failure) { return failure.code; }
  catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

#include "portable_profile.inc"
}  // namespace gesher::usb_storage
