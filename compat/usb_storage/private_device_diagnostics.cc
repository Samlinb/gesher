// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "private_device_diagnostics.h"
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <shlobj.h>
#include <array>
#include <cstdlib>
#include <vector>

namespace gesher::usb_storage {
namespace {
struct Handle {
  HANDLE value = INVALID_HANDLE_VALUE;
  explicit Handle(HANDLE h) : value(h) {}
  ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
};
std::string Utf8(const std::wstring& text) {
  const int count = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  std::string result(count, '\0');
  if (count) WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), count, nullptr, nullptr);
  return result;
}
DWORD ProfileHash(const std::u16string& profile, std::wstring* result) {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return ERROR_GEN_FAILURE;
  BCRYPT_HASH_HANDLE state = nullptr;
  if (BCryptCreateHash(algorithm, &state, nullptr, 0, nullptr, 0, 0) < 0) {
    BCryptCloseAlgorithmProvider(algorithm, 0); return ERROR_GEN_FAILURE;
  }
  std::array<BYTE, 32> hash{};
  const bool ok = BCryptHashData(state,
      reinterpret_cast<PUCHAR>(const_cast<char16_t*>(profile.data())), static_cast<ULONG>(profile.size() * sizeof(char16_t)), 0) >= 0 &&
      BCryptFinishHash(state, hash.data(), static_cast<ULONG>(hash.size()), 0) >= 0;
  BCryptDestroyHash(state); BCryptCloseAlgorithmProvider(algorithm, 0);
  if (!ok) return ERROR_GEN_FAILURE;
  constexpr wchar_t hex[] = L"0123456789abcdef";
  for (BYTE byte : hash) { *result += hex[byte >> 4]; *result += hex[byte & 15]; }
  return ERROR_SUCCESS;
}
// Keep every directory component pinned without delete sharing. Never
// follow a junction, even if an administrator has replaced part of the tree.
DWORD PinDirectory(const std::wstring& path, std::vector<std::unique_ptr<Handle>>* pins,
                   DWORD final_access = FILE_READ_ATTRIBUTES) {
  if (path.size() < 3 || path[1] != L':' || path[2] != L'\\') return ERROR_INVALID_NAME;
  size_t end = 3;
  while (true) {
    const auto part = path.substr(0, end);
    auto handle = std::make_unique<Handle>(CreateFileW(part.c_str(),
        end == path.size() ? final_access : FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (handle->value == INVALID_HANDLE_VALUE) return GetLastError();
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle->value, &info)) return GetLastError();
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_CANT_ACCESS_FILE;
    pins->push_back(std::move(handle));
    if (end == path.size()) return ERROR_SUCCESS;
    end = path.find(L'\\', end + (end == 3 ? 0 : 1));
    if (end == std::wstring::npos) end = path.size();
  }
}
DWORD CreateOutput(HANDLE desktop, const std::wstring& path, HANDLE* output) {
  if (!ImpersonateLoggedOnUser(desktop)) return GetLastError();
  *output = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  const DWORD status = *output == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  if (!RevertToSelf()) std::abort();
  return status;
}
// Query only owner/DACL and attributes, never SACLs or private application data.
// Keep the returned text bounded even when the rejected root has an unusual ACL.
DWORD RootSecuritySnapshot(const std::wstring& path, std::string* snapshot) {
  std::vector<std::unique_ptr<Handle>> pins;
  DWORD status = PinDirectory(path, &pins, FILE_READ_ATTRIBUTES | READ_CONTROL);
  if (status != ERROR_SUCCESS) return status;
  const HANDLE directory = pins.back()->value;
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(directory, &info)) return GetLastError();
  if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_CANT_ACCESS_FILE;
  PSECURITY_DESCRIPTOR raw = nullptr;
  constexpr SECURITY_INFORMATION fields = OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
  status = GetSecurityInfo(directory, SE_FILE_OBJECT, fields, nullptr, nullptr, nullptr, nullptr, &raw);
  const std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
  if (status != ERROR_SUCCESS) return status;
  if (!raw || !IsValidSecurityDescriptor(raw)) return ERROR_INVALID_SECURITY_DESCR;
  if (GetSecurityDescriptorLength(raw) > 128 * 1024) return ERROR_BUFFER_OVERFLOW;
  LPWSTR text = nullptr;
  ULONG length = 0;
  if (!ConvertSecurityDescriptorToStringSecurityDescriptorW(raw, SDDL_REVISION_1, fields, &text, &length))
    return GetLastError();
  const std::unique_ptr<void, decltype(&LocalFree)> sddl(text, LocalFree);
  if (!length || length > 256 * 1024) return ERROR_BUFFER_OVERFLOW;
  const std::wstring encoded(text);
  if (encoded.size() > 256 * 1024) return ERROR_BUFFER_OVERFLOW;
  *snapshot = "path\t" + Utf8(path) + "\nattributes\t" + std::to_string(info.dwFileAttributes) +
      "\nowner_dacl_sddl\t" + Utf8(encoded) + "\n";
  return ERROR_SUCCESS;
}
DWORD WriteRootSecuritySnapshot(const std::wstring& path, const std::wstring& target, HANDLE desktop) {
  std::string snapshot;
  const DWORD status = RootSecuritySnapshot(path, &snapshot);
  if (status != ERROR_SUCCESS) return status;
  HANDLE raw = INVALID_HANDLE_VALUE;
  const DWORD created = CreateOutput(desktop, target, &raw);
  if (created != ERROR_SUCCESS) return created;
  Handle output(raw);
  DWORD written = 0;
  if (!WriteFile(output.value, snapshot.data(), static_cast<DWORD>(snapshot.size()), &written, nullptr))
    return GetLastError();
  return written == snapshot.size() ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
}
DWORD CopyLog(const std::wstring& source, const std::wstring& target, HANDLE desktop) {
  Handle input(CreateFileW(source.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (input.value == INVALID_HANDLE_VALUE) return GetLastError();
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(input.value, &info)) return GetLastError();
  if (GetFileType(input.value) != FILE_TYPE_DISK || info.nNumberOfLinks != 1 ||
      (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) return ERROR_CANT_ACCESS_FILE;
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(input.value, &size)) return GetLastError();
  HANDLE raw = INVALID_HANDLE_VALUE;
  const DWORD created = CreateOutput(desktop, target, &raw);
  if (created != ERROR_SUCCESS) return created;
  Handle output(raw);
  // Copy the initial length: a live writer must not make collection unbounded.
  std::array<BYTE, 65536> buffer{};
  LONGLONG remaining = size.QuadPart;
  while (remaining > 0) {
    const DWORD count = static_cast<DWORD>((remaining < static_cast<LONGLONG>(buffer.size())) ? remaining : buffer.size());
    DWORD read = 0, written = 0;
    if (!ReadFile(input.value, buffer.data(), count, &read, nullptr)) return GetLastError();
    if (!read) return ERROR_HANDLE_EOF;
    if (!WriteFile(output.value, buffer.data(), read, &written, nullptr)) return GetLastError();
    if (written != read) return ERROR_WRITE_FAULT;
    remaining -= read;
  }
  return ERROR_SUCCESS;
}
}
DWORD PrivateDeviceDiagnostics(const PrivateDeviceRequest& request,
    const std::wstring& broker_directory, const std::wstring& desktop_sid,
    HANDLE desktop_token, std::string* report) {
  PWSTR raw = nullptr;
  const HRESULT found = SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DONT_VERIFY, nullptr, &raw);
  if (FAILED(found)) return HRESULT_CODE(found);
  const std::wstring common(raw); CoTaskMemFree(raw);
  std::wstring hash;
  DWORD status = ProfileHash(request.profile, &hash);
  if (status != ERROR_SUCCESS) return status;
  const std::wstring protected_root = common + L"\\Gesher Protected Android";
  const std::wstring logs = protected_root + L"\\" + desktop_sid + L"\\desktop-" + hash + L"\\logs";
  if (request.operation == PrivateDeviceOperation::kLogsLocation) {
    *report = Utf8(logs) + "\n"; return ERROR_SUCCESS;
  }
  if (request.operation != PrivateDeviceOperation::kExportLogs || request.arguments.size() != 1) return ERROR_INVALID_PARAMETER;
  const std::wstring destination(request.arguments[0].begin(), request.arguments[0].end());
  if (destination.size() < 3 || destination[1] != L':' || destination[2] != L'\\') return ERROR_INVALID_NAME;
  // All destination creation happens with the original desktop token, even
  // when another administrator supplied the UAC credentials.
  if (!ImpersonateLoggedOnUser(desktop_token)) return GetLastError();
  const bool created = CreateDirectoryW(destination.c_str(), nullptr) != FALSE;
  status = created ? ERROR_SUCCESS : GetLastError();
  if (!RevertToSelf()) std::abort();
  if (status != ERROR_SUCCESS) return status;
  DWORD first_error = ERROR_SUCCESS;
  const auto record = [&](const std::wstring& name, DWORD error) {
    *report += std::to_string(error) + "\t" + Utf8(name) + "\n";
    if (error != ERROR_SUCCESS && first_error == ERROR_SUCCESS) first_error = error;
  };
  record(protected_root + L" [owner/DACL]", WriteRootSecuritySnapshot(protected_root,
      destination + L"\\root-security.txt", desktop_token));
  for (const auto& source : {broker_directory, logs}) {
    const bool broker = source == broker_directory;
    std::vector<std::unique_ptr<Handle>> pins;
    status = PinDirectory(source, &pins);
    if (status != ERROR_SUCCESS) { record(source, status); continue; }
    if (broker) {
      for (const auto* leaf : {L"protected-startup.log", L"protected-installation.log"})
        record(source + L"\\" + leaf, CopyLog(source + L"\\" + leaf, destination + L"\\broker-" + leaf, desktop_token));
      continue;
    }
    WIN32_FIND_DATAW entry{};
    const HANDLE search = FindFirstFileW((source + L"\\*").c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) { record(source, GetLastError()); continue; }
    do {
      const std::wstring leaf(entry.cFileName);
      if (leaf == L"." || leaf == L"..") continue;
      if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { record(source + L"\\" + leaf, ERROR_DIRECTORY); continue; }
      record(source + L"\\" + leaf, CopyLog(source + L"\\" + leaf, destination + L"\\runtime-" + leaf, desktop_token));
    } while (FindNextFileW(search, &entry));
    const DWORD enumeration = GetLastError(); FindClose(search);
    if (enumeration != ERROR_NO_MORE_FILES) record(source, enumeration);
  }
  // The elevated launcher has no inherited console pipe. Persist the report
  // as a desktop-owned file so its unelevated caller can inspect partial results.
  HANDLE raw_report = INVALID_HANDLE_VALUE;
  status = CreateOutput(desktop_token, destination + L"\\collection.tsv", &raw_report);
  if (status != ERROR_SUCCESS) return status;
  Handle report_file(raw_report);
  DWORD written = 0;
  if (!WriteFile(report_file.value, report->data(), static_cast<DWORD>(report->size()), &written, nullptr)) return GetLastError();
  if (written != report->size()) return ERROR_WRITE_FAULT;
  return first_error;
}
}
