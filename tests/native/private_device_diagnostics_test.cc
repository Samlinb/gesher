// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Real Windows file operations against disposable fixtures; no service or boot.
#include "../../compat/usb_storage/private_device_diagnostics.cc"
#include <winioctl.h>
#include <cstdio>
#include <cstring>
#include <stdexcept>
namespace {
void Check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
void Put(const std::wstring& path, const std::string& bytes) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
  Check(file != INVALID_HANDLE_VALUE, "create fixture");
  DWORD written = 0;
  const bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
  CloseHandle(file); Check(ok, "write fixture");
}
std::string Read(const std::wstring& path) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  Check(file != INVALID_HANDLE_VALUE, "read fixture");
  const DWORD size = GetFileSize(file, nullptr); std::string bytes(size, '\0'); DWORD read = 0;
  const bool ok = ReadFile(file, bytes.data(), size, &read, nullptr) && read == size;
  CloseHandle(file); Check(ok, "read all bytes"); return bytes;
}
void AddDesktopGrant(const std::wstring& path, HANDLE token) {
  alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  DWORD bytes = 0;
  Check(GetTokenInformation(token, TokenUser, user, sizeof(user), &bytes) != FALSE, "query fixture desktop SID");
  LPWSTR raw_sid = nullptr;
  Check(ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user)->User.Sid, &raw_sid) != FALSE,
      "format fixture desktop SID");
  const std::unique_ptr<void, decltype(&LocalFree)> sid(raw_sid, LocalFree);
  const std::wstring policy = L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" +
      std::wstring(raw_sid) + L")";
  PSECURITY_DESCRIPTOR raw = nullptr;
  Check(ConvertStringSecurityDescriptorToSecurityDescriptorW(policy.c_str(), SDDL_REVISION_1, &raw, nullptr) != FALSE,
      "parse fixture desktop grant");
  const std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
  PACL dacl = nullptr; BOOL present = FALSE, defaulted = FALSE;
  Check(GetSecurityDescriptorDacl(raw, &present, &dacl, &defaulted) && present && dacl, "read fixture DACL");
  Check(SetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
      nullptr, nullptr, dacl, nullptr) == ERROR_SUCCESS, "apply actual Explorer-style fixture grant");
}
void Junction(const std::wstring& path, const std::wstring& target) {
  Check(CreateDirectoryW(path.c_str(), nullptr) != FALSE, "create fixture junction");
  gesher::usb_storage::Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  Check(file.value != INVALID_HANDLE_VALUE, "open fixture junction");
  const std::wstring native = L"\\??\\" + target;
  struct Header {
    DWORD tag;
    WORD length, reserved, substitute_offset, substitute_length, print_offset, print_length;
  } header{IO_REPARSE_TAG_MOUNT_POINT, 0, 0, 0, static_cast<WORD>(native.size() * sizeof(wchar_t)),
      static_cast<WORD>((native.size() + 1) * sizeof(wchar_t)), static_cast<WORD>(target.size() * sizeof(wchar_t))};
  std::vector<BYTE> buffer(sizeof(header) + (native.size() + target.size() + 2) * sizeof(wchar_t));
  header.length = static_cast<WORD>(buffer.size() - 8);
  std::memcpy(buffer.data(), &header, sizeof(header));
  std::memcpy(buffer.data() + sizeof(header), native.c_str(), header.substitute_length);
  std::memcpy(buffer.data() + sizeof(header) + header.print_offset, target.c_str(), header.print_length);
  DWORD returned = 0;
  Check(DeviceIoControl(file.value, FSCTL_SET_REPARSE_POINT, buffer.data(), static_cast<DWORD>(buffer.size()),
      nullptr, 0, &returned, nullptr) != FALSE, "set actual fixture junction");
}
}
int wmain() try {
  using namespace gesher::usb_storage;
  HANDLE token = nullptr;
  Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE, &token) != FALSE, "desktop token");
  Handle desktop(token);
  wchar_t temporary[32768]{};
  Check(GetTempPathW(static_cast<DWORD>(std::size(temporary)), temporary) != 0, "temp directory");
  const auto root = std::wstring(temporary) + L"gesher-diagnostics-test-" + std::to_wstring(GetCurrentProcessId());
  Check(CreateDirectoryW(root.c_str(), nullptr) != FALSE, "fresh fixture root");
  AddDesktopGrant(root, token);
  const std::string bytes(5 * 1024 * 1024 + 17, 'x');
  const auto source = root + L"\\source.log", copied = root + L"\\copied.log", link = root + L"\\link.log";
  Put(source, bytes);
  Check(CopyLog(source, copied, token) == ERROR_SUCCESS, "stream log beyond reply limit");
  Check(Read(copied) == bytes && Read(source) == bytes, "all bytes copied, source unchanged");
  Check(CopyLog(source, copied, token) == ERROR_FILE_EXISTS, "never overwrite destination");
  Check(CreateHardLinkW(link.c_str(), source.c_str(), nullptr) != FALSE, "fixture hardlink");
  Check(CopyLog(link, root + L"\\rejected.log", token) == ERROR_CANT_ACCESS_FILE, "reject hard-linked sources");
  Check(DeleteFileW(link.c_str()) != FALSE, "remove fixture link");
  Check(CopyLog(root, root + L"\\rejected.log", token) != ERROR_SUCCESS, "reject source directories");
  std::string security_before, security_after;
  Check(RootSecuritySnapshot(root, &security_before) == ERROR_SUCCESS, "query owner/DACL on rejected-style root");
  const auto security = root + L"\\security.txt";
  Check(WriteRootSecuritySnapshot(root, security, token) == ERROR_SUCCESS, "write desktop-owned security snapshot");
  Check(Read(security) == security_before && security_before.find("owner_dacl_sddl\tO:") != std::string::npos &&
      security_before.find("D:P") != std::string::npos && security_before.find(";OICI;FA;;;") != std::string::npos,
      "include actual owner and Explorer-style explicit grant");
  Check(RootSecuritySnapshot(root, &security_after) == ERROR_SUCCESS && security_before == security_after &&
      Read(source) == bytes, "snapshot preserves root owner, ACL, attributes and source data");
  Check(WriteRootSecuritySnapshot(root, security, token) == ERROR_FILE_EXISTS, "snapshot never overwrites destination");
  const auto junction = root + L"\\junction";
  Junction(junction, root);
  Check(WriteRootSecuritySnapshot(junction, root + L"\\rejected-security.txt", token) == ERROR_CANT_ACCESS_FILE &&
      GetFileAttributesW((root + L"\\rejected-security.txt").c_str()) == INVALID_FILE_ATTRIBUTES,
      "reject reparse security source before creating output");
  Check(RemoveDirectoryW(junction.c_str()) != FALSE, "remove fixture junction only");
  std::wstring hash;
  Check(ProfileHash({}, &hash) == ERROR_SUCCESS && hash == L"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "native default profile hash");
  PrivateDeviceRequest request; request.operation = PrivateDeviceOperation::kLogsLocation;
  std::string report;
  Check(PrivateDeviceDiagnostics(request, root, L"S-1-5-21-0-0-0-999999", token, &report) == ERROR_SUCCESS &&
      report.find("desktop-" + Utf8(hash) + "\\logs\n") != std::string::npos, "resolve stopped runtime without boot");
  Put(root + L"\\protected-startup.log", "startup fixture");
  Put(root + L"\\protected-installation.log", "installation fixture");
  request.operation = PrivateDeviceOperation::kExportLogs;
  const auto output = root + L"\\collected";
  request.arguments.emplace_back(output.begin(), output.end()); report.clear();
  Check(PrivateDeviceDiagnostics(request, root, L"S-1-5-21-0-0-0-999999", token, &report) != ERROR_SUCCESS, "missing runtime reported as partial");
  Check(Read(output + L"\\broker-protected-startup.log") == "startup fixture", "collect broker before unavailable runtime");
  Check(Read(output + L"\\collection.tsv") == report, "persist partial collection report for UAC caller");
  Check(report.find(" [owner/DACL]") != std::string::npos, "security snapshot outcome included in export report");
  if (!DeleteFileW((output + L"\\root-security.txt").c_str()))
    Check(GetLastError() == ERROR_FILE_NOT_FOUND, "remove optional actual root security snapshot");
  for (const auto* leaf : {L"broker-protected-startup.log", L"broker-protected-installation.log", L"collection.tsv"})
    Check(DeleteFileW((output + L"\\" + leaf).c_str()) != FALSE, "remove output fixture");
  Check(RemoveDirectoryW(output.c_str()) != FALSE, "remove output directory");
  for (const auto* leaf : {L"source.log", L"copied.log", L"security.txt", L"protected-startup.log", L"protected-installation.log"})
    Check(DeleteFileW((root + L"\\" + leaf).c_str()) != FALSE, "remove source fixture");
  Check(RemoveDirectoryW(root.c_str()) != FALSE, "remove fixture directory");
  std::puts("PASS: stopped-runtime diagnostics, readonly root security, reparse refusal, full streaming and partial reporting"); return 0;
} catch (const std::exception& error) { std::fprintf(stderr, "%s (win32=%lu)\n", error.what(), GetLastError()); return 1; }
